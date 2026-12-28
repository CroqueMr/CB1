/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "cb1_hdr10_expert.h"
#include <libavutil/dovi_meta.h>
#include <libavutil/mem.h>
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "hdr10_expert_fixture.h"
#include "cm4_reference.h"

/* V6 uses a 13-byte L8 with Clip at opposite endpoints and neutral L2. */
static AVDOVIDmData clip_anchor(unsigned id,unsigned clip)
{
    AVDOVIDmData a=player_led_l8(2048,2048);
    a.l8.target_display_index=a.dvbridge_original_bytes[0]=id;
    a.l8.ms_weight=2048;
    a.dvbridge_original_bytes[8]=8;
    a.l8.clip_trim=clip;
    a.dvbridge_original_length=13;
    a.dvbridge_original_bytes[11]=clip>>8;
    a.dvbridge_original_bytes[12]=clip;
    return a;
}

static double decoded_clip(const struct cb1_hdr10_expert_plan *plan)
{
    struct dvbridge_cm4_coefficients c;
    assert(dvbridge_creative_cm4_coefficients(&c,&plan->creative));
    return c.clip_strength;
}

static void check_scene_saturation(void)
{
    for(int dv=0;dv<2;dv++){
        size_t bytes;
        AVDOVIMetadata *m=player_led_saturation_fixture(&bytes);
        struct dvbridge_policy policy=player_led_saturation_target(dv);
        struct cb1_hdr10_expert_plan p;
        struct dvbridge_cm4_coefficients c,decoded;
        /* Independent red-axis reference for a 4,000-nit master on a 600-nit target. */
        assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
        assert(c.saturation_gain==.9375 && p.scene.max_pq==3696);
        assert(fabs(c.saturation_radius-.4682943551)<1e-7);
        assert(fabs(c.saturation_limit-.9838534860)<1e-6);
        /* Slope, offset, power and midpoint move the projected intensity,
         * never the red-axis radius or the authored gain. */
        for(unsigned field=1;field<=8;field*=2){
            for(int i=2;i<=3;i++)
                *av_dovi_get_ext(m,i)=player_led_colour_anchor(i==2?1:49,2048,1792);
            player_led_saturation_shape(m,field);
            assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
            assert(c.saturation_gain==.9375 && fabs(c.saturation_radius-.4682943551)<1e-7);
            const double limits[]={0,.9527727392,1.0490312363,0,.9919795975,0,0,0,0.9803865307059195};
            assert(fabs(c.saturation_limit-limits[field])<1e-6);
        }
        for(int i=2;i<=3;i++)*av_dovi_get_ext(m,i)=player_led_colour_anchor(i==2?1:49,2048,1792);
        av_dovi_get_ext(m,0)->l1.max_pq=3079;
        const unsigned masters[]={3388,3696,4095};
        for(unsigned n=0;n<3;n++){
            av_dovi_get_color(m)->source_max_pq=masters[n];
            assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
            assert(c.saturation_gain==.9375 && p.scene.max_pq==3079);
            assert(fabs(c.saturation_radius-.4509063211)<1e-7);
            assert(fabs(c.saturation_limit-1.009645037)<1e-6);
            assert(dvbridge_creative_cm4_coefficients(&decoded,&p.creative));
            assert(decoded.saturation_radius==c.saturation_radius &&
                   decoded.saturation_limit==c.saturation_limit);
        }
        av_dovi_get_color(m)->source_max_pq=3696;
        /* L3 adds 512 PQ codes and Clip removes 256, each exactly once. */
        AVDOVIDmData *l3=av_dovi_get_ext(m,1);
        l3->l3.max_pq_offset=2304;
        l3->dvbridge_original_bytes[1]=9;
        for(int i=2;i<=3;i++){
            AVDOVIDmData *trim=av_dovi_get_ext(m,i);
            trim->l8.clip_trim=1792;
            trim->dvbridge_original_bytes[11]=7;
        }
        assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
        assert(p.scene.max_pq==3335 && fabs(c.saturation_limit-.998798305)<1e-6);
        assert(cb1_player_led_prepare_options(&p,&c,&policy,m,bytes,false,false,true));
        assert(p.creative.cm4_scene_radius==0 && fabs(c.saturation_limit-.9321221214)<1e-7);
        for(int i=2;i<=3;i++)*av_dovi_get_ext(m,i)=player_led_colour_anchor(i==2?1:49,2048,1792);
        l3->l3.max_pq_offset=2048;
        l3->dvbridge_original_bytes[1]=8;
        av_dovi_get_ext(m,0)->l1=(AVDOVIDmLevel1){0};
        assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
        assert(!p.scene.max_pq && c.saturation_limit==1 && c.saturation_radius>0);
        double black[3];
        assert(dvbridge_creative_cm4_apply(&c,(double[]){0,0,0},black));
        assert(black[0]==0 && black[1]==0 && black[2]==0);
        /* Missing scene data uses the source peak, unlike an authored black scene. */
        *av_dovi_get_ext(m,0)=*av_dovi_get_ext(m,5);
        m->num_ext_blocks=5;
        assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
        assert(p.scene.max_pq==3696 && !p.scene.has_scene_avg);
        assert(isfinite(c.saturation_limit) && c.saturation_limit>0);
        av_free(m);
    }
}

static void check_scene_clip(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,3696,2081}};
    m->num_ext_blocks=3;
    const unsigned words[]={0,1792,2048,2304,4095};
    const unsigned shifted[]={1648,3440,3696,3952,4095};
    for(unsigned route=0;route<2;route++){
        struct dvbridge_policy policy={.revision=1,
            .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
        for(unsigned i=0;i<5;i++){
            *av_dovi_get_ext(m,2)=clip_anchor(48,words[i]);
            struct cb1_hdr10_expert_plan plan;
            struct dvbridge_cm4_coefficients cm4;
            assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
            assert(plan.creative.analysis[1]==3696 && plan.creative.analysis[2]==2081);
            assert(plan.scene.max_pq==shifted[i]);
            assert(plan.tone.input_avg==fminf(2081,shifted[i])/4095);
            const float target=pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,1000);
            assert(fabs(plan.tone.input_max-fmaxf(target,shifted[i]/4095.f))<1e-6);
            assert(plan.tone.function==(shifted[i]/4095.f>target?
                &pl_tone_map_st2094_10:&pl_tone_map_clip));
            assert(cm4.clip_strength==0);
            assert(!(plan.creative.applied_levels&(1u<<3)));
            assert(!!(plan.creative.applied_levels&(1u<<8))==(words[i]!=2048));
        }
    }
    av_free(m);
}

static void check_mid_contrast_inputs(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,2600,1800}};
    m->num_ext_blocks=4;
    for(unsigned route=0;route<2;route++){
        const struct dvbridge_policy policy={.revision=1,
            .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
        for(unsigned mid=0;mid<2;mid++){
            AVDOVIDmData *a=av_dovi_get_ext(m,2);
            *a=clip_anchor(48,2304);
            a->l8.target_mid_contrast=mid?3072:2048;
            a->dvbridge_original_bytes[10]=a->l8.target_mid_contrast>>4;
            /* Change only one L3 component at a time, including a neutral control. */
            for(int field=-1;field<3;field++){
                const unsigned lo=field==0?2100:2048;
                const unsigned hi=field==1?2080:2048;
                const unsigned avg=field==2?2176:2048;
                *av_dovi_get_ext(m,3)=(AVDOVIDmData){.level=3,.l3={lo,hi,avg},
                    .dvbridge_raw_magic=0x41424456,.dvbridge_original_length=5,
                    .dvbridge_original_bytes={lo>>4,(lo&15)<<4|(hi>>8),hi,avg>>4,(avg&15)<<4}};
                struct cb1_hdr10_expert_plan plan;
                struct dvbridge_cm4_coefficients cm4;
                assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
                assert(plan.tone.function==&pl_tone_map_clip);
                assert(plan.scene.max_pq==plan.creative.analysis[1]+256);
                assert(plan.tone.input_avg==plan.creative.analysis[2]/4095.f && !plan.tone.cb1_cm4_pivot);
                assert(plan.creative.analysis[2]==(field==2?2056:1800));
                assert(!!(plan.creative.applied_levels&(1u<<3))==(mid && field>=0));
                assert(!!(plan.creative.l8_coverage.applied&(1u<<7))==mid);
                assert(!!(plan.creative.l8_coverage.preserved&(1u<<7))!=mid);
            }
        }
    }
    av_free(m);
}

static void check_pq_boundary(void)
{
    static const struct { double peak; unsigned code; bool compressed; } cases[]={
        {2484.7523795329257,3483,false},
        {2484.7523795329257,3485,false},
        {2484.7523795329257,3487,true},
        {397,2669,false},
        {355,2620,true},
    };
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    m->num_ext_blocks=4;
    *av_dovi_get_ext(m,2)=clip_anchor(49,2048);
    *av_dovi_get_ext(m,3)=l3_offsets(2048,2048,2048);
    for(unsigned route=0;route<2;route++){
        struct dvbridge_policy policy={.revision=1,.expert_black_nits=.005,
            .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
        for(unsigned i=0;i<sizeof(cases)/sizeof(cases[0]);i++){
            policy.tv.peak_nits=cases[i].peak;
            const unsigned code=cases[i].code;
            *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,code,code}};
            struct cb1_hdr10_expert_plan p;
            struct dvbridge_cm4_coefficients c;
            assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
            assert(p.creative.analysis[1]==code && p.creative.analysis[2]==code);
            assert(!(p.creative.applied_levels&(1u<<3)));
            assert(p.tone.input_avg<=p.tone.input_max);
            if(cases[i].compressed){
                assert(p.tone.function==&pl_tone_map_st2094_10 && p.tone.lut_size==1024);
                assert(p.tone.input_max==code/4095.f && p.tone.output_max<p.tone.input_max);
                if(cases[i].peak==355)assert(fabs(p.tone.output_max*4095.0-2619.984927)<.0002);
            }else{
                assert(p.tone.function==&pl_tone_map_clip && p.tone.lut_size==4096);
                assert(p.tone.input_max==p.tone.output_max);
            }
        }
    }
    av_free(m);
}

static void check_empty_contrast_range(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    m->num_ext_blocks=4;
    AVDOVIDmData *a=av_dovi_get_ext(m,2);
    for(unsigned route=0;route<2;route++){
        struct dvbridge_policy policy={.revision=1,.expert_black_nits=.005,
            .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
        struct cb1_hdr10_expert_plan p;
        struct dvbridge_cm4_coefficients c;
        for(unsigned word=1024;word<=3072;word+=2048){
            for(unsigned l3=0;l3<2;l3++){
                *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,2081,1229}};
                *av_dovi_get_ext(m,3)=l3_offsets(2048,l3?1024:2048,2048);
                *a=clip_anchor(49,l3?2048:0);
                a->l8.target_mid_contrast=word;
                a->dvbridge_original_bytes[10]=word>>4;
                assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
                assert(p.scene.max_pq==(l3?34:33) && p.mid_contrast_bias==0);
                assert(p.creative.l8_coverage.applied==(l3?0u:1u<<7));
                assert(p.creative.l8_coverage.preserved&(1u<<6));
                assert(!!(p.creative.applied_levels&(1u<<3))==l3);
                assert(!!(p.creative.applied_levels&(1u<<8))==!l3);
            }
        }
        *av_dovi_get_ext(m,3)=l3_offsets(2048,2048,2048);
        for(unsigned step=0;step<2;step++){
            *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={916,916+step,916}};
            assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
            assert((p.mid_contrast_bias!=0)==step);
            assert(!!(p.creative.l8_coverage.applied&(1u<<6))==step);
        }
        // The scene can extend beyond black without reaching a single LUT sample.
        static const struct { unsigned maximum; double black; bool active; } scenes[]={
            {2110,.005,false},{2111,.005,true},{2291,.224,false},{2291,.223,true},
        };
        for(unsigned i=0;i<sizeof(scenes)/sizeof(scenes[0]);i++){
            policy.expert_black_nits=scenes[i].black;
            *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,
                .l1={i<2?0:354,scenes[i].maximum,i<2?1229:2290}};
            for(unsigned word=1024;word<=3072;word+=2048){
                *a=clip_anchor(49,0);
                a->l8.target_mid_contrast=word;
                a->dvbridge_original_bytes[10]=word>>4;
                assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
                assert((p.mid_contrast_bias!=0)==scenes[i].active);
                assert(!!(p.creative.l8_coverage.applied&(1u<<6))==scenes[i].active);
                assert(p.creative.l8_coverage.applied&(1u<<7));
                assert(!(p.creative.applied_levels&(1u<<3)));
            }
        }
        // The last interior knot can be too close to the pivot to move
        // even one float by the smallest authored Mid step.
        for(unsigned word=2047;word<=2049;word+=2){
            *a=clip_anchor(49,0);
            a->l8.target_mid_contrast=word;
            a->dvbridge_original_bytes[10]=word>>4;
            a->dvbridge_original_bytes[11]=(word&15)<<4;
            for(unsigned visible=0;visible<2;visible++){
                policy.expert_black_nits=visible?.223:.2233;
                assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
                assert(!!p.mid_contrast_bias==visible);
                assert(p.creative.l8_coverage.applied==((1u<<7)|(visible<<6)));
            }
        }
        // Clip moves the maximum from 121 to 122. Both remain below black.
        policy.expert_black_nits=.05;
        *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,2081,1229}};
        *av_dovi_get_ext(m,3)=l3_offsets(2048,1068,1474);
        *a=clip_anchor(49,2049);
        a->l8.target_mid_contrast=3072;
        a->dvbridge_original_bytes[10]=192;
        assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
        assert(p.scene.max_pq==122 && p.mid_contrast_bias==0);
        assert(!p.creative.l8_coverage.applied && (p.creative.l8_coverage.preserved&0xc0)==0xc0);
        assert(p.creative.applied_levels&(1u<<3));
    }
    av_free(m);
}

static void write_xy_words(AVColorPrimariesDesc *p,uint8_t *raw,const int xy[8])
{
    AVCIExy *points[]={&p->prim.r,&p->prim.g,&p->prim.b,&p->wp};
    for(unsigned i=0;i<8;i++){
        uint16_t word=(uint16_t)xy[i];
        raw[2*i]=word>>8;
        raw[2*i+1]=word;
        AVRational *q=i%2?&points[i/2]->y:&points[i/2]->x;
        *q=(AVRational){xy[i],32767};
    }
}

static void write_primaries(AVColorPrimariesDesc *p,uint8_t *raw,unsigned id)
{
    /* Indexed and signed xy forms of the nine mastering gamuts, including white. */
    static const int xy[][8]={
        {22282, 10485, 8683, 22609, 4915, 1966, 10246, 10780},
        {20971, 10813, 9830, 19660, 4915, 1966, 10246, 10780},
        {23199, 9568, 5570, 26115, 4292, 1507, 10246, 10780},
        {20643, 11141, 10158, 19496, 5079, 2294, 10246, 10780},
        {20971, 10813, 9502, 19660, 4915, 1966, 10246, 10780},
        {22282, 10485, 8683, 22609, 4915, 1966, 10289, 11501},
        {24074, 8693, 0, 32767, 3, -2523, 10540, 11064},
        {23920, 9175, 4587, 28016, 3277, -1638, 10246, 10780},
        {25100, 9011, 7373, 26214, 2916, -2851, 10246, 10780},
    };
    write_xy_words(p,raw,xy[id]);
}

static void l9_equivalent_primaries(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    m->num_ext_blocks=3;
    AVDOVIDmData *l9=av_dovi_get_ext(m,2);
    for(unsigned route=0;route<2;route++){
        struct dvbridge_policy policy={.revision=1,
            .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_P3_D65}};
        struct cb1_hdr10_expert_plan indexed,custom;
        struct dvbridge_cm4_coefficients cm4;
        for(unsigned id=0;id<9;id++){
            *l9=(AVDOVIDmData){.level=9,.l9={.source_primary_index=id},
                .dvbridge_raw_magic=0x41424456,.dvbridge_original_length=1,.dvbridge_original_bytes={id}};
            assert(cb1_player_led_prepare(&indexed,&cm4,&policy,m,bytes,false));
            assert(indexed.creative.mastering_primaries_present);
            *l9=(AVDOVIDmData){.level=9,.l9={.source_primary_index=255},
                .dvbridge_raw_magic=0x41424456,.dvbridge_original_length=17,.dvbridge_original_bytes={255}};
            AVColorPrimariesDesc *p=&l9->l9.source_display_primaries;
            write_primaries(p,l9->dvbridge_original_bytes+1,id);
            assert(cb1_player_led_prepare(&custom,&cm4,&policy,m,bytes,false));
            assert(pl_raw_primaries_equal(&custom.source.color.hdr.prim,&indexed.source.color.hdr.prim));
            /* A one-code difference in white alone must remain a custom gamut. */
            l9->dvbridge_original_bytes[16]^=1;
            p->wp.y.num^=1;
            assert(cb1_player_led_prepare(&custom,&cm4,&policy,m,bytes,false));
            assert(custom.source.color.hdr.prim.white.y!=indexed.source.color.hdr.prim.white.y);
        }
    }
    av_free(m);
}

static void player_led_effective_controls(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    for(unsigned route=0;route<2;route++){
        struct dvbridge_policy policy={.revision=1,
            .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
        struct cb1_hdr10_expert_plan plan;
        struct dvbridge_cm4_coefficients cm4;
        *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,2851,2081}};
        m->num_ext_blocks=3;
        for(unsigned i=0;i<2;i++){
            AVDOVIDmData *a=av_dovi_get_ext(m,2);
            *a=clip_anchor(48,i?2600:1984);
            a->l8.trim_slope=2112;
            a->dvbridge_original_bytes[1]=0x84;
            assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
            assert(plan.creative.applied_levels&(1u<<8));
            assert(plan.creative.l8_coverage.applied==(i?0x81u:1u));
        }

        /* The signed biases cancel at the PQ midpoint, unlike their exponents. */
        policy.tv.peak_nits=774.868977983048;
        av_dovi_get_ext(m,0)->l1.max_pq=3696;
        m->num_ext_blocks=4;
        for(unsigned i=0;i<2;i++){
            AVDOVIDmData *a=av_dovi_get_ext(m,2+i);
            *a=clip_anchor(i?48:27,2048);
            a->l8.trim_slope=2112;
            a->dvbridge_original_bytes[1]=0x84;
            a->l8.target_mid_contrast=i?1792:2304;
            a->dvbridge_original_bytes[10]=a->l8.target_mid_contrast>>4;
        }
        assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
        assert(plan.creative.cm4_weight==.5 && plan.mid_contrast_bias==0);
        assert(plan.creative.l8_coverage.applied==1);
        assert(plan.creative.l8_coverage.preserved==0xfe);

        /* The same zero in the tone parameters can mean two different things. */
        av_dovi_get_ext(m,0)->l1.avg_pq=0;
        assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
        assert(plan.tone.input_avg==0 && plan.scene.has_scene_avg);
        *av_dovi_get_ext(m,0)=*av_dovi_get_ext(m,3);
        m->num_ext_blocks=3;
        assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
        assert(plan.tone.input_avg==0 && !plan.scene.has_scene_avg);
    }
    av_free(m);
}

static void player_led_clip(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,3559,2191}};
    AVDOVIDmData *l2=av_dovi_get_ext(m,1);
    m->num_ext_blocks=3;
    struct dvbridge_policy policy={.revision=1,.mode=DVBRIDGE_MODE_HDR10_EXPERT,
        .tv={775,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
    for(unsigned route=0;route<2;route++){
        policy.mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT;
        for(unsigned i=0;i<3;i++){
            const unsigned clip=(unsigned[]){0,2048,4095}[i];
            *av_dovi_get_ext(m,2)=clip_anchor(28,clip);
            struct cb1_hdr10_expert_plan plan;
            struct dvbridge_cm4_coefficients cm4;
            assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
            assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM4);
            assert(plan.creative.l8_coverage.applied==(clip==2048?0u:1u<<7));
            assert(!(plan.creative.applied_levels&((1u<<2)|(1u<<3))));
            /* The 600 nit edit fades to neutral at the mastering peak. */
            const double gain=(3696.0-plan.creative.cm4_output.max_pq)/(3696.0-2851);
            assert(fabs(decoded_clip(&plan)-gain*((int)clip-2048)/8192)<1e-12);
            assert(plan.tone_shape[0]==0 && plan.tone_shape[1]==0 && plan.tone_shape[2]==0);
        }
        /* A compatibility trim must not leak into a neutral HDR anchor. */
        l2->l2.trim_slope=3072;
        *av_dovi_get_ext(m,2)=clip_anchor(28,2048);
        struct cb1_hdr10_expert_plan plan;
        struct dvbridge_cm4_coefficients cm4;
        assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
        assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM4 && plan.tone_shape[0]==0);
        assert(!plan.creative.l2_coverage.applied && decoded_clip(&plan)==0);
        l2->l2.trim_slope=2048;
    }
    av_free(m);
}

static AVDOVIDmData target_l10(unsigned id,unsigned peak,unsigned minimum)
{
    return (AVDOVIDmData){.level=10,.l10={.target_display_index=id,
        .target_max_pq=peak,.target_min_pq=minimum,.target_primary_index=0},
        .dvbridge_raw_magic=0x41424456,.dvbridge_original_length=5,
        .dvbridge_original_bytes={id,peak>>4,((peak&15)<<4)|(minimum>>8),minimum,0}};
}

static void l10_equivalent_primaries(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    av_dovi_get_ext(m,0)->l1.max_pq=2851;
    *av_dovi_get_ext(m,1)=player_led_colour_anchor(70,2048,1920);
    *av_dovi_get_ext(m,2)=player_led_colour_anchor(71,2048,2432);
    for(unsigned route=0;route<2;route++)
    for(unsigned id=0;id<3;id++){
        struct dvbridge_policy p={.revision=1,
            .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={1000,DVBRIDGE_PANEL_OLED,
                (int[]){DVBRIDGE_GAMUT_P3_D65,DVBRIDGE_GAMUT_BT709,DVBRIDGE_GAMUT_BT2020}[id]}};
        AVDOVIDmData indexed=target_l10(70,3078,0),other=target_l10(71,3080,0);
        indexed.l10.target_primary_index=indexed.dvbridge_original_bytes[4]=id;
        other.l10.target_primary_index=other.dvbridge_original_bytes[4]=id;
        *av_dovi_get_ext(m,3)=other;
        AVDOVIDmData custom=indexed;
        custom.l10.target_primary_index=custom.dvbridge_original_bytes[4]=255;
        custom.dvbridge_original_length=21;
        write_primaries(&custom.l10.target_display_primaries,custom.dvbridge_original_bytes+5,id);
        struct cb1_hdr10_expert_plan plan;
        struct dvbridge_cm4_coefficients cm4,baseline;
        /* Opposite saturation trims only two PQ codes apart. Compare before rounding. */
        for(unsigned pass=0;pass<4;pass++){
            m->num_ext_blocks=pass<2?5:6;
            *av_dovi_get_ext(m,4)=pass%2?custom:indexed;
            *av_dovi_get_ext(m,5)=pass%2?indexed:custom;
            assert(cb1_player_led_prepare(&plan,&cm4,&p,m,bytes,false));
            assert(plan.creative.cm4_lower.target.display_index==70);
            assert(plan.creative.cm4_upper.target.display_index==71);
            assert(pl_raw_primaries_equal(&plan.creative.cm4_lower.target.primaries,
                                           &plan.creative.cm4_upper.target.primaries));
            if(!pass)baseline=cm4;
            assert(cm4.saturation_gain==baseline.saturation_gain);
            assert(fabs((cm4.saturation_gain-1)*4096-(id==1?128:59.5))<.25);
        }
        /* A different white makes only the duplicate target ambiguous. */
        custom.dvbridge_original_bytes[20]^=1;
        custom.l10.target_display_primaries.wp.y.num^=1;
        *av_dovi_get_ext(m,4)=custom;
        for(unsigned n=5;n<=6;n++){
            m->num_ext_blocks=n;
            assert(cb1_player_led_prepare(&plan,&cm4,&p,m,bytes,false));
            assert(!plan.creative.cm4_lower.present && plan.creative.cm4_upper.target.display_index==71);
        }
    }
    av_free(m);
}

static AVDOVIDmData l10_xy(unsigned id,unsigned peak,const int xy[8])
{
    AVDOVIDmData t=target_l10(id,peak,0);
    t.l10.target_primary_index=t.dvbridge_original_bytes[4]=255;
    t.dvbridge_original_length=21;
    write_xy_words(&t.l10.target_display_primaries,t.dvbridge_original_bytes+5,xy);
    return t;
}

static void player_led_l10_edid_cell(void)
{
    static const struct {
        unsigned pq,version,preset;
        double nits,reported[6],fitted[6];
    } displays[]={
        {3079,1,48,1000,{174,82,68,177,38,15},
            {.678820917,.319389288,.265625,.69140625,.1484375,.05859375}},
        {3079,1,49,1000,{181,75,44,204,34,12},
            {.707001599,.292937161,.17105914,.796005826,.1328125,.046875}},
        {3485,2,49,2484.75237953,{176,80,63,180,38,13},
            {.686872540034,.3118315377,.24609375,.703125,.147480345728,.0530262825808}},
    };
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    av_dovi_get_ext(m,0)->l1.max_pq=3696;
    av_dovi_get_ext(m,1)->l2.trim_slope=3072;
    *av_dovi_get_ext(m,2)=l3_offsets(2048,2048,2112);
    *av_dovi_get_ext(m,3)=(AVDOVIDmData){.level=9,.l9={.source_primary_index=0},
        .dvbridge_raw_magic=0x41424456,.dvbridge_original_length=1,.dvbridge_original_bytes={0}};
    *av_dovi_get_ext(m,4)=(AVDOVIDmData){.level=254,.l254={0,2},
        .dvbridge_raw_magic=0x41424456,.dvbridge_original_length=2,.dvbridge_original_bytes={0,2}};
    const AVDOVIDmData trim=player_led_colour_anchor(70,2048,2432);
    for(unsigned route=0;route<2;route++)
    for(unsigned i=0;i<sizeof(displays)/sizeof(displays[0]);i++){
        struct dvbridge_policy p={.revision=1,.lldv_edid_generation=1,.lldv_edid_version=displays[i].version,
            .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={displays[i].nits,DVBRIDGE_PANEL_OLED,i?DVBRIDGE_GAMUT_BT2020:DVBRIDGE_GAMUT_P3_D65}};
        const unsigned peak=displays[i].pq;
        av_dovi_get_ext(m,1)->l2.target_max_pq=peak;
        int xy[8]={[6]=10246,[7]=10780};
        for(unsigned j=0;j<6;j++){
            p.lldv_primaries[j]=displays[i].fitted[j];
            p.lldv_reported_primaries[j]=displays[i].reported[j]/256;
            xy[j]=lround(32767*p.lldv_reported_primaries[j]);
        }
        p.lldv_trim_gamut=dvbridge_lldv_trim_gamut(p.lldv_reported_primaries);
        const int red=xy[0];
        struct cb1_hdr10_expert_plan plan;
        struct dvbridge_cm4_coefficients c,standard;
        *av_dovi_get_ext(m,5)=trim;
        m->num_ext_blocks=7;
        /* G5 Rx - 37 and - 36 straddle the implicit master on the colour
         * axis. Both are inside the same reported cell, unlike Rx - 64. */
        const int offset[]={0,-1,-36,-37,-63,-64,-1};
        for(unsigned k=0;k<sizeof(offset)/sizeof(offset[0]);k++){
            xy[0]=red+offset[k];
            xy[7]=10780+(k==6);
            *av_dovi_get_ext(m,6)=l10_xy(70,peak,xy);
            assert(cb1_player_led_prepare(&plan,&c,&p,m,bytes,false));
            if(k>=5){
                assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM29_COMPATIBILITY);
                assert(plan.creative.l2_coverage.applied && !plan.creative.l8_coverage.applied);
                continue;
            }
            assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM4 && !plan.creative.l2_coverage.applied);
            assert(plan.creative.cm4_lower.target.display_index==70 && plan.creative.cm4_upper.target.display_index==70);
            assert(plan.tone_shape[0]==0 && plan.tone.input_avg==(float)(1500./4095+64./2048) && (plan.creative.applied_levels&(1u<<3)));
            assert(plan.creative.l8_coverage.applied==16 && (c.saturation_gain-1)*4096==384);
            assert(lround(plan.creative.cm4_lower.target.primaries.red.x*32767)==xy[0]);
        }
        xy[7]=10780;
        /* Keep the authored peak, but project the same display cell consistently
         * across it. The L10 words themselves must survive unchanged. */
        for(int d=-1;d<=1;d++)for(int sign=-1;sign<=1;sign+=2){
            *av_dovi_get_ext(m,5)=player_led_colour_anchor(70,2048-128*sign,2048+384*sign);
            xy[0]=red;
            *av_dovi_get_ext(m,6)=l10_xy(70,peak+d,xy);
            assert(cb1_player_led_prepare(&plan,&standard,&p,m,bytes,false));
            for(int j=-63;j<=63;j++){
                xy[0]=red+j;
                *av_dovi_get_ext(m,6)=l10_xy(70,peak+d,xy);
                assert(cb1_player_led_prepare(&plan,&c,&p,m,bytes,false));
                assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM4);
                const struct dvbridge_cm4_anchor *a=d>0?&plan.creative.cm4_upper:&plan.creative.cm4_lower;
                assert(a->target.max_pq==peak+d && lround(a->target.primaries.red.x*32767)==xy[0]);
                assert(c.saturation_gain==standard.saturation_gain && c.chroma_base==standard.chroma_base);
            }
            if(i==2){
                const double sg=(c.saturation_gain-1)*4096*sign;
                assert(d>0 ? sg>380 && sg<381 : sg==384);
            }
        }
        /* A second ID for the reported grade does not add another gamut. */
        xy[0]=red;
        *av_dovi_get_ext(m,5)=trim;
        *av_dovi_get_ext(m,6)=l10_xy(70,peak+1,xy);
        *av_dovi_get_ext(m,7)=player_led_colour_anchor(71,2048,2432);
        *av_dovi_get_ext(m,8)=l10_xy(71,peak+1,xy);
        assert(cb1_player_led_prepare(&plan,&standard,&p,m,bytes,false));
        m->num_ext_blocks=9;
        assert(cb1_player_led_prepare(&plan,&c,&p,m,bytes,false));
        assert(c.saturation_gain==standard.saturation_gain);
        /* An explicit copy of the implicit P3 master must neither veto the
         * custom grade nor make an actual master edit disappear. */
        xy[0]=red-37;
        const unsigned minimum=av_dovi_get_color(m)->source_min_pq;
        for(int order=0;order<2;order++){
            *av_dovi_get_ext(m,5+order)=trim;
            *av_dovi_get_ext(m,7+order)=l10_xy(70,peak,xy);
            AVDOVIDmData *control=av_dovi_get_ext(m,6-order),*master=av_dovi_get_ext(m,8-order);
            *control=player_led_colour_anchor(71,2048,2048);
            *master=target_l10(71,3696,minimum);
            assert(cb1_player_led_prepare(&plan,&c,&p,m,bytes,false));
            assert(plan.creative.cm4_lower.target.display_index==70 && (c.saturation_gain-1)*4096==384);
            *control=player_led_colour_anchor(71,2048,2049);
            assert(cb1_player_led_prepare(&plan,&c,&p,m,bytes,false));
            assert(plan.creative.cm4_upper.target.display_index==71 && !plan.creative.cm4_lower.present);
            *control=player_led_colour_anchor(71,2048,2048);
            *master=target_l10(71,3696,minimum+1);
            assert(cb1_player_led_prepare(&plan,&c,&p,m,bytes,false));
            assert(plan.creative.cm4_upper.target.display_index==71 && !plan.creative.cm4_lower.present);
        }
        xy[0]=red-1;
        const AVDOVIDmData near=l10_xy(70,peak,xy);
        const AVDOVIDmData preset=player_led_colour_anchor(displays[i].preset,2048,1920);
        *av_dovi_get_ext(m,5)=preset;
        m->num_ext_blocks=6;
        assert(cb1_player_led_prepare(&plan,&standard,&p,m,bytes,false));
        for(unsigned order=0;order<2;order++){
            *av_dovi_get_ext(m,5+order)=trim;
            *av_dovi_get_ext(m,6-order)=preset;
            *av_dovi_get_ext(m,7)=near;
            m->num_ext_blocks=8;
            assert(cb1_player_led_prepare(&plan,&c,&p,m,bytes,false));
            assert(plan.creative.cm4_lower.target.display_index==displays[i].preset);
            assert(c.saturation_gain==standard.saturation_gain);
            *av_dovi_get_ext(m,6-order)=player_led_colour_anchor(71,2048,1920);
            *av_dovi_get_ext(m,7+order)=near;
            m->num_ext_blocks=9;
            xy[0]=red;
            *av_dovi_get_ext(m,8-order)=l10_xy(71,peak,xy);
            assert(cb1_player_led_prepare(&plan,&c,&p,m,bytes,false));
            assert(plan.creative.cm4_lower.target.display_index==71 && c.saturation_gain==1-128./4096);
            *av_dovi_get_ext(m,9)=player_led_colour_anchor(71,2048,2432);
            m->num_ext_blocks=10;
            assert(cb1_player_led_prepare(&plan,&c,&p,m,bytes,false));
            assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM29_COMPATIBILITY);
            m->num_ext_blocks=9;
            /* An alias for the same HDR grade is not an ambiguous neighbour. */
            xy[0]=red-1;
            *av_dovi_get_ext(m,8-order)=l10_xy(71,peak,xy);
            assert(cb1_player_led_prepare(&plan,&c,&p,m,bytes,false));
            assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM29_COMPATIBILITY);
            *av_dovi_get_ext(m,6-order)=player_led_colour_anchor(71,2048,2432);
            assert(cb1_player_led_prepare(&plan,&c,&p,m,bytes,false));
            assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM4 && !plan.creative.l2_coverage.applied);
            assert(plan.creative.cm4_lower.target.display_index==70 &&
                   plan.creative.cm4_upper.target.display_index==70);
            assert((c.saturation_gain-1)*4096==384 && plan.tone.input_avg==(float)(1500./4095+64./2048));

            *av_dovi_get_ext(m,9)=clip_anchor(42,4095);
            *av_dovi_get_ext(m,10)=clip_anchor(42,0);
            m->num_ext_blocks=11;
            assert(cb1_player_led_prepare(&plan,&c,&p,m,bytes,false));
            assert(plan.creative.cm4_lower.target.display_index==70 && (c.saturation_gain-1)*4096==384);
            m->num_ext_blocks=9;

            AVDOVIDmData *alias=av_dovi_get_ext(m,6-order);
            alias->l8.saturation_vector_field[0]=alias->dvbridge_original_bytes[13]=255;
            assert(cb1_player_led_prepare(&plan,&c,&p,m,bytes,false));
            assert(plan.creative.cm4_lower.target.display_index==70 && (c.saturation_gain-1)*4096==384);
            *alias=player_led_colour_anchor(71,2048,2432);

            AVDOVIDmData *other=av_dovi_get_ext(m,8-order);
            other->l10.target_min_pq=other->dvbridge_original_bytes[3]=1;
            assert(cb1_player_led_prepare(&plan,&c,&p,m,bytes,false));
            assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM29_COMPATIBILITY);
            *other=l10_xy(71,peak+1,xy);
            assert(cb1_player_led_prepare(&plan,&c,&p,m,bytes,false));
            assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM29_COMPATIBILITY);
            /* Distinct conflicting grades in the same EDID cell cannot elect one another. */
            xy[0]=red-2;
            *other=l10_xy(71,peak,xy);
            assert(cb1_player_led_prepare(&plan,&c,&p,m,bytes,false));
            assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM29_COMPATIBILITY);
            *av_dovi_get_ext(m,6-order)=player_led_colour_anchor(71,2048,1920);
            assert(cb1_player_led_prepare(&plan,&c,&p,m,bytes,false));
            assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM29_COMPATIBILITY);
        }
    }
    av_free(m);
}

static void home_reference_colour(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    *av_dovi_get_ext(m,1)=player_led_colour_anchor(1,2507,2500);
    *av_dovi_get_ext(m,2)=(AVDOVIDmData){.level=9,.l9={.source_primary_index=2},
        .dvbridge_raw_magic=0x41424456,.dvbridge_original_length=1,.dvbridge_original_bytes={2}};
    *av_dovi_get_ext(m,3)=player_led_colour_anchor(70,2048,2048);
    *av_dovi_get_ext(m,4)=target_l10(70,3696,0);
    AVDOVIDmData *t=av_dovi_get_ext(m,4);
    t->l10.target_primary_index=t->dvbridge_original_bytes[4]=2;
    for(unsigned route=0;route<2;route++){
        struct dvbridge_policy p={.revision=1,
            .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={600,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
        struct cb1_hdr10_expert_plan plan;
        struct dvbridge_cm4_coefficients cm4,baseline;
        av_dovi_get_color(m)->source_max_pq=3696;
        /* A redundant neutral grade must leave the home trim unchanged. */
        for(unsigned pass=0;pass<3;pass++){
            m->num_ext_blocks=3+pass;
            assert(cb1_player_led_prepare(&plan,&cm4,&p,m,bytes,false));
            assert(plan.creative.cm4_lower.target.display_index==1);
            assert(plan.creative.cm4_colour_resolved);
            assert(plan.creative.l8_coverage.applied==24 && plan.creative.cm4_scene_radius>0);
            assert(plan.creative.applied_levels&(1u<<8));
            assert(fabs(plan.creative.cm4_colour[0]-89)<.1);
            assert(fabs(plan.creative.cm4_colour[1]-87.64)<.1);
            if(!pass)baseline=cm4;
            assert(cm4.chroma_base==baseline.chroma_base && cm4.saturation_gain==baseline.saturation_gain);
        }
        /* Outside the P3 master on the colour axis, the PQ weight is still nonzero. */
        m->num_ext_blocks=2;
        av_dovi_get_color(m)->source_max_pq=3079;
        assert(cb1_player_led_prepare(&plan,&cm4,&p,m,bytes,false));
        assert(plan.creative.cm4_weight>0 && plan.creative.cm4_weight<1);
        assert(cm4.chroma_base==1 && cm4.saturation_gain==1);
        assert(!plan.creative.l8_coverage.applied && !plan.creative.cm4_scene_radius);
        assert(!(plan.creative.applied_levels&(1u<<8)));
        p.tv.gamut=DVBRIDGE_GAMUT_BT709;
        assert(cb1_player_led_prepare(&plan,&cm4,&p,m,bytes,false));
        assert(!plan.creative.cm4_colour_resolved && cm4.chroma_base>1 && cm4.saturation_gain>1);
    }
    av_free(m);
}

static void neutral_master_position(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    av_dovi_get_color(m)->source_max_pq=3388;
    *av_dovi_get_ext(m,1)=player_led_colour_anchor(70,3072,2048);
    *av_dovi_get_ext(m,2)=target_l10(70,3387,0);
    /* A P3 grade one PQ word below a 2000-nit master makes even a
     * fractional shift of the neutral endpoint observable. */
    for(unsigned route=0;route<2;route++){
        struct dvbridge_policy p={.revision=1,
            .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={585,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
        *av_dovi_get_ext(m,3)=player_led_colour_anchor(37,2048,2048);
        struct cb1_hdr10_expert_plan plan;
        struct dvbridge_cm4_coefficients cm4;
        for(unsigned n=3;n<=4;n++){
            m->num_ext_blocks=n;
            assert(cb1_player_led_prepare(&plan,&cm4,&p,m,bytes,false));
            assert(plan.creative.cm4_colour_resolved && cm4.chroma_base==1);
        }
        /* 1997 nits still rounds to the author's PQ 3388. */
        p.tv.peak_nits=1997;
        p.tv.gamut=DVBRIDGE_GAMUT_P3_D65;
        *av_dovi_get_ext(m,3)=player_led_colour_anchor(37,2304,1792);
        assert(cb1_player_led_prepare(&plan,&cm4,&p,m,bytes,false));
        assert(plan.creative.cm4_colour[0]==256 && plan.creative.cm4_colour[1]==-256);
    }
    av_free(m);
}

static void player_led_master_grade(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    static const unsigned anchors[][2]={{27,2851},{48,3079},{37,3388}};
    for(unsigned i=0;i<3;i++)for(unsigned route=0;route<2;route++){
        const unsigned code=anchors[i][1];
        av_dovi_get_color(m)->source_max_pq=code;
        av_dovi_get_ext(m,0)->l1.max_pq=code;
        for(int off=-1;off<=1;off++){
            struct dvbridge_policy policy={.revision=1,
                .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
                .tv={pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,(code+off)/4095.f),
                     DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_P3_D65}};
            for(int order=0;order<3;order++){
                m->num_ext_blocks=order==2?2:3;
                *av_dovi_get_ext(m,1+(order==1))=player_led_colour_anchor(anchors[i][0],2304,1792);
                if(order!=2)*av_dovi_get_ext(m,2-order)=(AVDOVIDmData){.level=9,
                    .dvbridge_raw_magic=0x41424456,.dvbridge_original_length=1};
                struct cb1_hdr10_expert_plan plan;
                struct dvbridge_cm4_coefficients c;
                assert(cb1_player_led_prepare(&plan,&c,&policy,m,bytes,false));
                assert(c.chroma_base==exp2(.0625) && c.saturation_gain==1-.0625);
                if(off==0)for(int delta=-1;delta<=1;delta+=2){
                    *av_dovi_get_ext(m,1+(order==1))=player_led_colour_anchor(70,2304,1792);
                    m->num_ext_blocks++;
                    *av_dovi_get_ext(m,m->num_ext_blocks-1)=target_l10(70,code+delta,0);
                    assert(cb1_player_led_prepare(&plan,&c,&policy,m,bytes,false));
                    assert(c.chroma_base==1 && c.saturation_gain==1);
                    m->num_ext_blocks--;
                }
            }
        }
    }
    av_free(m);
}

static void player_led_colour_controls(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    av_dovi_get_ext(m,0)->l1.max_pq=3696;
    m->num_ext_blocks=4;
    for(unsigned route=0;route<2;route++){
        struct dvbridge_policy policy={.revision=1,
            .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={774.868977983048,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
        struct cb1_hdr10_expert_plan plan;
        struct dvbridge_cm4_coefficients c;
        for(unsigned field=0;field<2;field++){
            for(unsigned order=0;order<2;order++){
                *av_dovi_get_ext(m,2+order)=player_led_colour_anchor(28,field?2048:1024,field?1024:2048);
                *av_dovi_get_ext(m,3-order)=player_led_colour_anchor(49,field?2048:3072,field?3072:2048);
                assert(cb1_player_led_prepare(&plan,&c,&policy,m,bytes,false));
                assert(plan.creative.cm4_weight==.5 && plan.creative.backend==DVBRIDGE_CREATIVE_CM4);
                assert(fabs(4096*(field?c.saturation_gain-1:log2(c.chroma_base))+33.81)<.25);
                assert((field?c.chroma_base:c.saturation_gain)==1);
                assert(plan.creative.l8_coverage.applied==(8u<<field) && !plan.creative.l2_coverage.applied);
                assert(plan.tone.function==&pl_tone_map_st2094_10);
            }
        }
        /* At equal effective trim the same pixel must have the same IPT
         * coordinates, including colours outside the P3 anchor. */
        policy.tv.peak_nits=1000;
        m->num_ext_blocks=3;
        const double cyan[]={10,300,300};
        double result[2][3];
        for(unsigned j=0;j<2;j++){
            *av_dovi_get_ext(m,2)=player_led_colour_anchor(48+j,2304,2048);
            assert(cb1_player_led_prepare(&plan,&c,&policy,m,bytes,false));
            assert(plan.creative.cm4_lower.target.display_index==48+j);
            assert(plan.creative.l8_coverage.applied==(j?8:0));
            assert(c.chroma_base==(j?exp2(.0625):1));
            assert(dvbridge_creative_cm4_apply(&c,cyan,result[j]));
        }
        assert(result[1][0]>0 && result[1][1]>cyan[1]);
        for(unsigned j=0;j<3;j++)assert(result[0][j]==cyan[j]);
        /* Beyond the last HDR trim the ungraded master is a neutral endpoint. */
        policy.tv.peak_nits=2600;
        *av_dovi_get_ext(m,2)=player_led_colour_anchor(49,3072,1024);
        m->num_ext_blocks=3;
        assert(cb1_player_led_prepare(&plan,&c,&policy,m,bytes,false));
        double w=1; /* BT.2020 extends beyond both P3 master and ID 49. */
        assert(fabs(log2(c.chroma_base)-w/4)<1e-12);
        assert(fabs(c.saturation_gain-1+w/4)<1e-12);
        assert(plan.creative.l8_coverage.applied==0x18);
        m->num_ext_blocks=4;
    }
    av_free(m);
}

static void player_led_hdr_aliases(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    for(unsigned route=0;route<2;route++){
        struct dvbridge_policy policy={.revision=1,
            .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_P3_D65}};
        struct cb1_hdr10_expert_plan plan;
        struct dvbridge_cm4_coefficients c;
        m->num_ext_blocks=6;
        for(unsigned order=0;order<2;order++){
            *av_dovi_get_ext(m,2+order)=player_led_colour_anchor(70,3072,2048);
            *av_dovi_get_ext(m,4+order)=target_l10(70,3079,0);
            *av_dovi_get_ext(m,5-order)=target_l10(71,3079,0);
            AVDOVIDmData *other=av_dovi_get_ext(m,3-order);
            *other=player_led_colour_anchor(71,3072,2048);
            other->l8.saturation_vector_field[0]=other->dvbridge_original_bytes[13]=255;
            other->l8.hue_vector_field[1]=other->dvbridge_original_bytes[20]=0;
            assert(cb1_player_led_prepare(&plan,&c,&policy,m,bytes,false));
            assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM4 && c.chroma_base==exp2(.25));
            assert(plan.creative.cm4_lower.target.display_index==70);
            assert(plan.creative.l8_coverage.applied==8 && (plan.creative.l8_coverage.preserved&0x300)==0x300);
            other->dvbridge_original_bytes[13]^=1;
            assert(!cb1_player_led_prepare(&plan,&c,&policy,m,bytes,false));
            *other=player_led_colour_anchor(71,1024,2048);
            assert(cb1_player_led_prepare(&plan,&c,&policy,m,bytes,false));
            assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM29_COMPATIBILITY);
        }
    }
    av_free(m);
}

static void player_led_preset_aliases(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    *av_dovi_get_ext(m,2)=(AVDOVIDmData){.level=9,.l9={.source_primary_index=2},
        .dvbridge_raw_magic=0x41424456,.dvbridge_original_length=1,.dvbridge_original_bytes={2}};
    for(unsigned route=0;route<2;route++)
    for(unsigned bt=0;bt<2;bt++){
        struct dvbridge_policy p={.revision=1,
            .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={1000,DVBRIDGE_PANEL_OLED,bt?DVBRIDGE_GAMUT_BT2020:DVBRIDGE_GAMUT_P3_D65}};
        const unsigned id=48+bt;
        const AVDOVIDmData preset=player_led_colour_anchor(id,2304,1792);
        const AVDOVIDmData alias=player_led_colour_anchor(20,2304,1792);
        AVDOVIDmData target=target_l10(20,3079,0);
        target.l10.target_primary_index=target.dvbridge_original_bytes[4]=bt?2:0;
        struct cb1_hdr10_expert_plan plan;
        struct dvbridge_cm4_coefficients c,baseline;
        for(unsigned peak=1000;peak<=1500;peak+=500){
            p.tv.peak_nits=peak;
            *av_dovi_get_ext(m,3)=preset;
            m->num_ext_blocks=4;
            assert(cb1_player_led_prepare(&plan,&baseline,&p,m,bytes,false));
            if(peak==1000)assert(baseline.chroma_base==exp2(.0625) && baseline.saturation_gain==.9375);
            /* Keep exactly one point, even when the custom ID sorts first. */
            for(unsigned order=0;order<2;order++){
                *av_dovi_get_ext(m,3+order)=preset;
                *av_dovi_get_ext(m,4-order)=alias;
                *av_dovi_get_ext(m,5)=target;
                m->num_ext_blocks=6;
                assert(cb1_player_led_prepare(&plan,&c,&p,m,bytes,false));
                assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM4);
                assert(plan.creative.cm4_lower.target.display_index==id);
                assert(!plan.creative.l2_coverage.applied && plan.creative.l8_coverage.applied==24);
                assert(c.chroma_base==baseline.chroma_base && c.saturation_gain==baseline.saturation_gain);
                *av_dovi_get_ext(m,4-order)=player_led_colour_anchor(20,2305,1792);
                assert(cb1_player_led_prepare(&plan,&c,&p,m,bytes,false));
                assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM29_COMPATIBILITY);
            }
        }
        /* A preset with no specified black cannot reconcile two different minima. */
        *av_dovi_get_ext(m,3)=alias;
        *av_dovi_get_ext(m,4)=preset;
        *av_dovi_get_ext(m,5)=target;
        *av_dovi_get_ext(m,6)=player_led_colour_anchor(71,2304,1792);
        AVDOVIDmData other=target_l10(71,3079,1);
        other.l10.target_primary_index=other.dvbridge_original_bytes[4]=bt?2:0;
        *av_dovi_get_ext(m,7)=other;
        m->num_ext_blocks=8;
        assert(cb1_player_led_prepare(&plan,&c,&p,m,bytes,false));
        assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM29_COMPATIBILITY);
        /* Contradictory descriptions of a single ID must also stay unresolved. */
        other.l10.target_display_index=other.dvbridge_original_bytes[0]=20;
        m->num_ext_blocks=6;
        for(unsigned order=0;order<2;order++){
            *av_dovi_get_ext(m,4+order)=target;
            *av_dovi_get_ext(m,5-order)=other;
            assert(cb1_player_led_prepare(&plan,&c,&p,m,bytes,false));
            assert(plan.creative.cm4_targets==DVBRIDGE_CM4_UNKNOWN_TARGET);
            assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM29_COMPATIBILITY);
        }
    }
    av_free(m);
}

static void player_led_colour_ties(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    m->num_ext_blocks=6;
    /* Two different triangles can give the same normalized red on the LMS axis.
     * Moving fitted green by one word puts it strictly nearer the display. */
    const int reported[]={22143,10496,8576,22527,4480,2048,10246,10780};
    for(unsigned route=0;route<2;route++)
    for(unsigned above=0;above<2;above++)
    for(unsigned shift=0;shift<2;shift++)
    for(unsigned swap=0;swap<2;swap++){
        const int fitted[]={22143,10496,8281+(above?1:-1)*(int)shift,21720,4594,2076,10246,10780};
        struct dvbridge_policy p={.revision=1,
            .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={above?1000:300,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020},
            .lldv_edid_generation=1,.lldv_edid_version=2,
            .lldv_reported_primaries={173./256,82./256,67./256,176./256,35./256,16./256}};
        for(unsigned i=0;i<6;i++)p.lldv_primaries[i]=fitted[i]/32767.;
        for(unsigned order=0;order<2;order++){
            for(unsigned i=0;i<2;i++){
                unsigned id=70+(i^swap);
                *av_dovi_get_ext(m,2+(i^order))=player_led_colour_anchor(id,2048,i?2432:1920);
                AVDOVIDmData *t=av_dovi_get_ext(m,4+i);
                *t=target_l10(id,2851,0);
                t->l10.target_primary_index=t->dvbridge_original_bytes[4]=255;
                t->dvbridge_original_length=21;
                write_xy_words(&t->l10.target_display_primaries,t->dvbridge_original_bytes+5,
                               i?fitted:reported);
            }
            struct cb1_hdr10_expert_plan plan;
            struct dvbridge_cm4_coefficients c;
            assert(cb1_player_led_prepare(&plan,&c,&p,m,bytes,false));
            const struct dvbridge_cm4_anchor *selected=above?&plan.creative.cm4_lower:&plan.creative.cm4_upper;
            assert(selected->target.display_index==70+swap);
            assert(plan.creative.cm4_colour_resolved && plan.creative.l8_coverage.applied==16);
            if(above)assert(shift?c.saturation_gain>1:c.saturation_gain<1);
            else assert(c.saturation_gain==1+(shift?384.:-128.)/4096);
        }
    }
    av_free(m);
}

static void player_led_low_hdr_target(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    m->num_ext_blocks=5;
    *av_dovi_get_ext(m,2)=player_led_colour_anchor(1,1024,2048);
    *av_dovi_get_ext(m,3)=player_led_colour_anchor(70,3072,2048);
    *av_dovi_get_ext(m,4)=target_l10(70,1988,0);
    for(unsigned route=0;route<2;route++){
        struct dvbridge_policy policy={.revision=1,
            .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={60,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_P3_D65}};
        struct cb1_hdr10_expert_plan plan;
        struct dvbridge_cm4_coefficients c;
        assert(cb1_player_led_prepare(&plan,&c,&policy,m,bytes,false));
        assert(!plan.creative.cm4_lower.present && plan.creative.cm4_upper.target.display_index==70);
        /* X at P3/60 lies between BT.709/100 and custom P3/1988 PQ. */
        assert(fabs(log2(c.chroma_base)*4096-238.93)<.25);
    }
    av_free(m);
}

static void player_led_target_groups(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    for(unsigned route=0;route<2;route++){
        const struct dvbridge_policy policy={.revision=1,
            .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_P3_D65}};
        struct cb1_hdr10_expert_plan plan;
        struct dvbridge_cm4_coefficients cm4;
        AVDOVIDmData *a=av_dovi_get_ext(m,2),*b=av_dovi_get_ext(m,3);
        AVDOVIDmData *lo=av_dovi_get_ext(m,4),*hi=av_dovi_get_ext(m,5);
        AVDOVIDmData *first=av_dovi_get_ext(m,6),*second=av_dovi_get_ext(m,7);
        *a=clip_anchor(70,1984);
        *b=target_l10(70,3079,0);
        m->num_ext_blocks=4;
        assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
        assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM4);
        float clean=pl_tone_map_sample(.5,&plan.tone);
        *lo=clip_anchor(71,1984);
        *hi=target_l10(71,3079,0);
        m->num_ext_blocks=6;
        assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
        assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM4 && pl_tone_map_sample(.5,&plan.tone)==clean);
        *first=clip_anchor(27,1984);
        *second=clip_anchor(37,2304);
        *lo=clip_anchor(71,2304);
        m->num_ext_blocks=8;
        for(unsigned order=0;order<2;order++){
            assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
            assert(plan.creative.cm4_lower.target.display_index==27);
            assert(plan.creative.cm4_upper.target.display_index==37);
            AVDOVIDmData saved=*a;*a=*lo;*lo=saved;
            saved=*b;*b=*hi;*hi=saved;
        }
        *a=clip_anchor(1,1984);
        m->num_ext_blocks=3;
        assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
        assert(plan.creative.cm4_lower.target.display_index==1);
        *b=clip_anchor(70,2304); /* Missing L10 is local to this trim. */
        *lo=target_l10(72,200,300); /* Unrelated invalid mastering range. */
        m->num_ext_blocks=5;
        assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
        assert(plan.creative.cm4_lower.target.display_index==1);
        *lo=target_l10(70,200,300); /* Invalid linked range is also local. */
        assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
        assert(plan.creative.cm4_lower.target.display_index==1);
        lo->dvbridge_original_bytes[0]=71; /* Conflicting copies are malformed. */
        assert(!cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
    }
    av_free(m);
}

static void custom_wide_gamut_targets(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    for(unsigned bt=0;bt<2;bt++){
        struct dvbridge_policy policy={.revision=1,.mode=DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={1000,DVBRIDGE_PANEL_OLED,bt?DVBRIDGE_GAMUT_BT2020:DVBRIDGE_GAMUT_P3_D65}};
        const struct pl_raw_primaries *prim=pl_raw_primaries_get(
            bt?PL_COLOR_PRIM_BT_2020:PL_COLOR_PRIM_DISPLAY_P3);
        const double xy[]={prim->red.x,prim->red.y,prim->green.x,prim->green.y,prim->blue.x,prim->blue.y};
        for(unsigned edid=0;edid<2;edid++){
            if(edid){
                policy.mode=DVBRIDGE_MODE_PLAYER_LED;
                policy.lldv_edid_generation=1;
                policy.lldv_edid_version=2;
                memcpy(policy.lldv_primaries,xy,sizeof(xy));
                memcpy(policy.lldv_reported_primaries,xy,sizeof(xy));
            }
            struct cb1_hdr10_expert_plan plan;
            struct dvbridge_cm4_coefficients cm4;
            AVDOVIDmData *trim=av_dovi_get_ext(m,2);
            *trim=player_led_l8(2304,2048);
            trim->l8.target_display_index=trim->dvbridge_original_bytes[0]=bt?48:49;
            m->num_ext_blocks=3;
            assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
            assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM4 && plan.tone_shape[0]==.125);
            trim->l8.target_display_index=trim->dvbridge_original_bytes[0]=70;
            const unsigned primary=bt?0:2;
            AVDOVIDmData *target=av_dovi_get_ext(m,3);
            *target=(AVDOVIDmData){.level=10,
                .l10={.target_display_index=70,.target_max_pq=3079,.target_primary_index=primary},
                .dvbridge_raw_magic=0x41424456,.dvbridge_original_length=5,
                .dvbridge_original_bytes={70,0xc0,0x70,0,primary}};
            m->num_ext_blocks=4;
            assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
            assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM4 && plan.tone_shape[0]==.125);
            assert(plan.creative.cm4_lower.target.transfer==PL_COLOR_TRC_UNKNOWN);
            assert(plan.creative.cm4_lower.target.display_index==70 && !plan.creative.l2_coverage.applied);

            *av_dovi_get_ext(m,4)=clip_anchor(bt?49:48,2048);
            m->num_ext_blocks=5;
            assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
            assert(plan.creative.cm4_lower.target.display_index==(bt?49:48) && !plan.tone_shape[0]);
            m->num_ext_blocks=4;
            target->l10.target_primary_index=target->dvbridge_original_bytes[4]=1;
            assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
            assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM29_COMPATIBILITY);
        }
    }
    av_free(m);
}

static void home_display_targets(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    struct dvbridge_policy policy={.revision=1,.mode=DVBRIDGE_MODE_HDR10_EXPERT,
        .tv={775,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
    for(unsigned route=0;route<2;route++){
        policy.mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT;
        struct cb1_hdr10_expert_plan plan;
        struct dvbridge_cm4_coefficients cm4;
        for(unsigned id=24;id<=25;id++){
            m->num_ext_blocks=3;
            *av_dovi_get_ext(m,2)=clip_anchor(id,4095);
            assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
            assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM4);
            const struct dvbridge_cm4_target *target=&plan.creative.cm4_lower.target;
            assert(target->display_index==id && target->transfer==PL_COLOR_TRC_PQ);
            assert(target->origin==DVBRIDGE_CM4_PRESET && target->max_pq==2547);
            assert(pl_raw_primaries_equal(&target->primaries,pl_raw_primaries_get(
                id==24?PL_COLOR_PRIM_DISPLAY_P3:PL_COLOR_PRIM_BT_2020)));
        }
        /* An explicit L10 can assign a different peak to the same ID. */
        *av_dovi_get_ext(m,3)=(AVDOVIDmData){.level=10,
            .l10={.target_display_index=25,.target_max_pq=2851,.target_primary_index=2},
            .dvbridge_raw_magic=0x41424456,.dvbridge_original_length=5,
            .dvbridge_original_bytes={25,0xb2,0x30,0,2}};
        m->num_ext_blocks=4;
        assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
        assert(plan.creative.cm4_lower.target.origin==DVBRIDGE_CM4_CUSTOM);
        assert(plan.creative.cm4_lower.target.max_pq==2851);
        m->num_ext_blocks=3;
        *av_dovi_get_ext(m,2)=clip_anchor(42,4095);
        assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
        assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM29_COMPATIBILITY);
        assert(!plan.creative.l8_coverage.applied);
    }
    av_free(m);
}

static void home_reference_interpolation(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,3559,2191}};
    av_dovi_get_ext(m,1)->l2.trim_slope=3072;
    struct dvbridge_policy policy={.revision=1,.mode=DVBRIDGE_MODE_HDR10_EXPERT,
        .tv={775,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
    const unsigned peaks[]={100,300,600,775,1000,2600,4000,5000};
    for(unsigned route=0;route<2;route++){
        policy.mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT;
        struct cb1_hdr10_expert_plan plan;
        struct dvbridge_cm4_coefficients cm4;
        for(unsigned j=0;j<2;j++){
            av_dovi_get_color(m)->source_max_pq=j?3696:3079;
            m->num_ext_blocks=3;
            for(unsigned k=0;k<3;k++){
                const unsigned clip=(unsigned[]){0,2048,4095}[k];
                *av_dovi_get_ext(m,2)=clip_anchor(1,clip);
                double previous=1;
                for(unsigned i=0;i<sizeof peaks/sizeof *peaks;i++){
                    policy.tv.peak_nits=peaks[i];
                    assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
                    assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM4);
                    assert(!plan.creative.l2_coverage.applied && plan.tone_shape[0]==0);
                    assert(plan.creative.cm4_lower.target.display_index==1);
                    assert(plan.creative.cm4_lower.target.transfer==PL_COLOR_TRC_BT_1886);
                    assert(!plan.creative.cm4_upper.present && cm4.detail_mix==0);
                    const double strength=decoded_clip(&plan);
                    assert(!!(plan.creative.applied_levels&(1u<<8))==(strength!=0));
                    assert(!(plan.creative.applied_levels&(1u<<3)));
                    const unsigned peak=plan.creative.cm4_output.max_pq;
                    const double gain=fmax(0,(plan.creative.master_pq-peak)/(plan.creative.master_pq-2081));
                    assert(fabs(strength-gain*((int)clip-2048)/8192)<1e-12);
                    assert(fabs(strength)<=previous);
                    previous=fabs(strength);
                }
            }
        }
        policy.tv.peak_nits=775;
        policy.tv.gamut=DVBRIDGE_GAMUT_BT709;
        assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
        assert(plan.creative.backend==DVBRIDGE_CREATIVE_CM4 && decoded_clip(&plan)>0);
        policy.tv.gamut=DVBRIDGE_GAMUT_BT2020;
        for(unsigned reverse=0;reverse<2;reverse++){
            m->num_ext_blocks=5;
            *av_dovi_get_ext(m,2+reverse)=clip_anchor(1,0);
            *av_dovi_get_ext(m,3-reverse)=clip_anchor(28,4095);
            *av_dovi_get_ext(m,4)=player_led_l3();
            policy.tv.peak_nits=300;
            assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
            assert(plan.creative.analysis[2]==2255);
            assert(plan.creative.applied_levels&(1u<<3));
            assert(plan.creative.cm4_lower.target.display_index==1);
            assert(plan.creative.cm4_upper.target.display_index==28);
            assert(fabs(decoded_clip(&plan)-(-.25+4095./8192*(2547-2081)/(2851-2081)))<1e-12);
            policy.tv.peak_nits=600;
            assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
            assert(plan.creative.cm4_lower.target.display_index==28);
            assert(decoded_clip(&plan)==2047./8192);
        }
    }
    av_free(m);
}

static void player_led_plan(void)
{
    struct dvbridge_policy policy={.revision=1,.mode=DVBRIDGE_MODE_HDR10_EXPERT,
        .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
    size_t bytes;AVDOVIMetadata *m=expert_fixture(&bytes,false);
    av_dovi_get_ext(m,1)->l2.trim_slope=3072;
    *av_dovi_get_ext(m,2)=player_led_l3();
    *av_dovi_get_ext(m,3)=player_led_l8(3072,2048);
    m->num_ext_blocks=4;
    struct cb1_hdr10_expert_plan p;
    struct dvbridge_cm4_coefficients cm4;
    assert(cb1_hdr10_expert_prepare(&p,&policy,m,bytes,false));
    assert(p.creative.backend==DVBRIDGE_CREATIVE_CM4 && (p.creative.applied_levels&(1u<<8)));
    assert(cb1_player_led_prepare(&p,&cm4,&policy,m,bytes,false));
    assert(p.creative.analysis[1]==3015 && p.creative.analysis[2]==1564);
    assert(p.creative.applied_levels&(1u<<3));
    assert(p.tone.input_avg==1564.f/4095 && !p.tone.cb1_cm4_pivot);
    assert(p.tone.function==&pl_tone_map_clip);
    assert(p.creative.backend==DVBRIDGE_CREATIVE_CM4 && cm4.sop[0]==1);
    assert(p.tone_shape[0]==.5 && !p.creative.l2_coverage.applied);
    assert(p.creative.l8_coverage.applied==1 && p.creative.l8_coverage.preserved==0x3fe);
    assert(p.mid_contrast_bias == 0 && cm4.mid_exponent == 1);
    AVDOVIDmData *mid = av_dovi_get_ext(m, 3);
    mid->l8.target_mid_contrast = 4095;
    mid->dvbridge_original_bytes[10] = 255;
    mid->dvbridge_original_bytes[11] = 248;
    assert(cb1_player_led_prepare(&p, &cm4, &policy, m, bytes, false));
    assert(p.mid_contrast_bias == 2047.f/4096 && cm4.mid_exponent == 1);
    assert(p.scene.active && p.scene.min_pq == 0 && p.scene.max_pq == 3015);
    assert(p.tone_shape[0] == .5f && p.tone_shape[1] == 0 && p.tone_shape[2] == 0);
    mid->l8.target_mid_contrast = 0;
    mid->dvbridge_original_bytes[10] = 0;
    mid->dvbridge_original_bytes[11] = 8;
    assert(cb1_player_led_prepare(&p, &cm4, &policy, m, bytes, false));
    assert(p.mid_contrast_bias == -.5f && cm4.mid_exponent == 1);
    *mid = player_led_l8(3072, 2048);
    av_dovi_get_ext(m,3)->l8.target_display_index=av_dovi_get_ext(m,3)->dvbridge_original_bytes[0]=48;
    assert(cb1_player_led_prepare(&p,&cm4,&policy,m,bytes,false));
    /* Cross-gamut HDR trims evaluate in their authored basis. */
    assert(p.creative.backend==DVBRIDGE_CREATIVE_CM4 && p.tone_shape[0]==.5);
    assert(p.creative.l8_coverage.applied==1 && !p.creative.l2_coverage.applied);
    assert(pl_raw_primaries_equal(&p.creative.cm4_output.primaries,
        pl_raw_primaries_get(PL_COLOR_PRIM_DISPLAY_P3)));
    *av_dovi_get_ext(m,4)=player_led_l8(1024,2048);
    m->num_ext_blocks=5;
    assert(cb1_player_led_prepare(&p,&cm4,&policy,m,bytes,false));
    assert(p.tone_shape[0]==-.5 && cm4.sop[0]==1 && p.creative.cm4_lower.target.display_index==49);
    m->num_ext_blocks=4;
    AVDOVIDmData *l8=av_dovi_get_ext(m,3);
    l8->l8.target_display_index=l8->dvbridge_original_bytes[0]=49;
    policy.tv.gamut=DVBRIDGE_GAMUT_P3_D65;
    assert(cb1_player_led_prepare(&p,&cm4,&policy,m,bytes,false));
    assert(p.tone_shape[0]==.5 && cm4.sop[0]==1 && p.creative.cm4_lower.target.display_index==49);
    policy.tv.gamut=DVBRIDGE_GAMUT_BT709;
    assert(cb1_player_led_prepare(&p,&cm4,&policy,m,bytes,false));
    assert(!p.creative.l8_coverage.applied && p.creative.backend==DVBRIDGE_CREATIVE_CM29_COMPATIBILITY);
    assert(!(p.creative.applied_levels&(1u<<3)));
    const float compatibility_avg=p.tone.input_avg;
    const float compatibility_max=p.tone.input_max;
    av_dovi_get_ext(m,2)->level=l8->level=0;
    assert(cb1_player_led_prepare(&p,&cm4,&policy,m,bytes,false));
    assert(p.creative.backend==DVBRIDGE_CREATIVE_CM29 && p.tone_shape[0]==.5);
    assert(p.tone.input_avg==compatibility_avg && p.tone.input_max==compatibility_max);
    av_dovi_get_ext(m,2)->level=3;
    l8->level=8;
    policy.tv.gamut=DVBRIDGE_GAMUT_BT2020;
    l8->l8.target_display_index=l8->dvbridge_original_bytes[0]=1;
    assert(cb1_hdr10_expert_prepare(&p,&policy,m,bytes,false));
    assert(!p.creative.l2_coverage.applied && p.creative.backend==DVBRIDGE_CREATIVE_CM4);
    assert(p.creative.cm4_lower.target.display_index==1 && p.creative.analysis[2]==1564);
    assert(p.tone_shape[0]>0 && p.tone_shape[0]<.5);
    l8->l8.target_display_index=l8->dvbridge_original_bytes[0]=48;
    struct dvbridge_policy edid={.mode=DVBRIDGE_MODE_PLAYER_LED,
        .tv={2484,DVBRIDGE_PANEL_UNSET,DVBRIDGE_GAMUT_BT2020},
        .expert_black_nits=.8,.lldv_edid_version=1,
        .lldv_primaries={.68,.31,.246,.703,.15,.052}};
    assert(cb1_player_led_prepare(&p,&cm4,&edid,m,bytes,false));
    assert(fabs(p.target.hdr.prim.green.x-.246)<1e-6 && cm4.sop[0]==1);
    const pl_matrix3x3 forward=pl_ipt_rgb2lms(&p.target.hdr.prim);
    for(int i=0;i<9;i++)assert(cm4.rgb_to_lms[i]==forward.m[i/3][i%3]);
    const double gain = .5 * (3696 - p.creative.cm4_output.max_pq) / (3696 - 3079);
    assert(fabs(p.tone_shape[0] - gain) < 1e-6);
    assert(p.creative.l8_coverage.applied && p.creative.cm4_output.primaries.red.x==
        pl_raw_primaries_get(PL_COLOR_PRIM_DISPLAY_P3)->red.x);
    assert(p.tone.output_min==pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,.8));
    edid.lldv_edid_version=2;
    edid.expert_black_nits=1.02892230075;
    assert(cb1_player_led_prepare(&p,&cm4,&edid,m,bytes,false));
    *av_dovi_get_ext(m,2)=(AVDOVIDmData){.level=3,.l3={2064,2048,2048},
        .dvbridge_raw_magic=0x41424456,.dvbridge_original_length=5,
        .dvbridge_original_bytes={0x81,0x08,0x00,0x80,0x00}};
    assert(cb1_player_led_prepare(&p,&cm4,&policy,m,bytes,false));
    assert(p.creative.analysis[0]==32 && (p.creative.applied_levels&(1u<<3)));
    assert(p.tone.input_min==p.tone.output_min);
    policy.tv.peak_nits=4000;
    assert(cb1_player_led_prepare(&p,&cm4,&policy,m,bytes,false));
    assert(p.tone.function==&pl_tone_map_clip && !(p.creative.applied_levels&(1u<<3)));
    policy.tv.peak_nits=1000;
    av_dovi_get_ext(m,2)->l3.min_pq_offset=2032;
    av_dovi_get_ext(m,2)->dvbridge_original_bytes[0]=0x7f;
    assert(cb1_player_led_prepare(&p,&cm4,&policy,m,bytes,false));
    assert(p.creative.analysis[0]==0 && p.creative.analysis[1]==3079 && p.creative.l1_present);
    assert(!(p.creative.applied_levels&(1u<<3)));
    av_dovi_get_ext(m,0)->l1.min_pq=100;
    assert(cb1_player_led_prepare(&p,&cm4,&policy,m,bytes,false));
    assert(p.creative.analysis[0]==68 && p.tone.cb1_cm4_min_pq==68 && !p.shadow_offset);
    /* With less than one PQ code of compression both floors saturate.
     * With enough headroom they must produce distinct shadow values. */
    assert(!(p.creative.applied_levels&(1u<<3)));
    policy.tv.peak_nits=600;
    assert(cb1_player_led_prepare(&p,&cm4,&policy,m,bytes,false));
    assert(p.creative.applied_levels&(1u<<3));
    policy.tv.peak_nits=1000;
    av_dovi_get_ext(m,2)->level=0;
    *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,0,0}};
    assert(cb1_player_led_prepare(&p,&cm4,&policy,m,bytes,false));
    assert(p.creative.l1_present && p.tone.function==&pl_tone_map_clip);
    av_free(m);
}

static void player_led_effective_scene(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    m->num_ext_blocks=3;
    for(unsigned route=0;route<2;route++){
        const struct dvbridge_policy policy={.revision=1,
            .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
        struct cb1_hdr10_expert_plan p;
        struct dvbridge_cm4_coefficients c;
        float reference[1024],curve[1024];
        for(int i=0;i<4;i++){
            const int d=(int[]){0,128,-128,0}[i];
            *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={354-2*d,3696,2081-2*d}};
            *av_dovi_get_ext(m,1)=clip_anchor(49,2048);
            /* A decoded CM4 marker can carry the same scene without L3. */
            *av_dovi_get_ext(m,2)=i==3 ? (AVDOVIDmData){.level=254,.l254={0,2},
                .dvbridge_raw_magic=0x41424456,.dvbridge_original_length=2,
                .dvbridge_original_bytes={0,2}} : l3_offsets(2048+d,2048,2048+d);
            m->num_ext_blocks=3;
            assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
            assert(p.tone.function==&pl_tone_map_st2094_10 && p.tone.lut_size==1024);
            assert(p.tone.input_avg==(float)(2081./4095-d/(2048.*4095)) && p.tone.cb1_cm4_pivot);
            assert(p.scene.min_pq==354 && p.scene.max_pq==3696);
            assert(!p.shadow_offset && p.tone.cb1_cm4_min_pq==354);
            assert(!!(p.creative.applied_levels&(1u<<3))==(d!=0));
            pl_tone_map_generate(curve,&p.tone);
            if(!i)memcpy(reference,curve,sizeof(curve));
            if(!d)assert(!memcmp(reference,curve,sizeof(curve)));
            for(int j=0;j<1024;j++){
                double expected=reference_cm4(j*3696./4095/1023,3696./4095,
                    p.tone.output_max,2081./4095-d/(2048.*4095),354./4095);
                assert(fabs(curve[j]-expected)<5e-7);
            }
        }
        /* An isolated trim on legacy analysis does not select CM4 adaptation. */
        m->num_ext_blocks=2;
        assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
        assert(!p.tone.cb1_cm4_pivot && !p.shadow_offset);
        m->num_ext_blocks=3;
        *av_dovi_get_ext(m,2)=clip_anchor(49,1920);
        for(unsigned i=0;i<2;i++){
            *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,3079,i?2744:3000}};
            *av_dovi_get_ext(m,1)=l3_offsets(2048,2048,i?2176:2048);
            assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
            assert(p.creative.analysis[2]==3000 && p.scene.max_pq==2951);
            assert(p.tone.input_avg==2951.f/4095 && !(p.creative.applied_levels&(1u<<3)));
        }
        *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={354,3696,2081}};
        *av_dovi_get_ext(m,1)=l3_offsets(2048,2048,2048);
        *av_dovi_get_ext(m,2)=(AVDOVIDmData){.level=254,.l254={0,0},
            .dvbridge_raw_magic=0x41424456,.dvbridge_original_length=2,.dvbridge_original_bytes={0,2}};
        assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
        assert(!p.shadow_offset && !(p.creative.applied_levels&(1u<<3)));
        av_dovi_get_ext(m,2)->l254.dm_version_index=2;
        assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
        assert(p.tone.cb1_cm4_min_pq==354 && !p.shadow_offset && !(p.creative.applied_levels&(1u<<3)));
        const unsigned floor=p.tone.cb1_cm4_min_pq;
        *av_dovi_get_ext(m,1)=l3_offsets(4095,2048,2048);
        assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
        assert(p.tone.cb1_cm4_min_pq==floor && !(p.creative.applied_levels&(1u<<3)));
        *av_dovi_get_ext(m,1)=*av_dovi_get_ext(m,2);
        m->num_ext_blocks=2;
        assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
        assert(p.tone.cb1_cm4_min_pq==floor && !p.creative.l3_present);

        /* L3 still moves the compressed pivot above the automatic knee. */
        m->num_ext_blocks=3;
        *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,3696,3500}};
        *av_dovi_get_ext(m,1)=l3_offsets(2048,2048,2112);
        AVDOVIDmData *trim=av_dovi_get_ext(m,2);
        *trim=clip_anchor(49,1920);
        assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
        assert(p.tone.input_avg==3568.f/4095 && (p.creative.applied_levels&(1u<<3)));
        trim->l8.target_mid_contrast=3072;
        trim->dvbridge_original_bytes[10]=192;
        assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
        assert(p.tone.input_avg==3568.f/4095 && (p.creative.applied_levels&(1u<<3)));
    }
    av_free(m);
}

static void player_led_analysis_without_l8(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,3696,2081}};
    *av_dovi_get_ext(m,2)=l3_offsets(2048,2048,2112);
    AVDOVIDmData *version=av_dovi_get_ext(m,3);
    *version=(AVDOVIDmData){.level=254,.l254={0,2},.dvbridge_raw_magic=0x41424456,
        .dvbridge_original_length=2,.dvbridge_original_bytes={0,2}};
    m->num_ext_blocks=4;
    for(unsigned route=0;route<2;route++){
        struct dvbridge_policy policy={.revision=1,
            .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
        struct cb1_hdr10_expert_plan p,ref;
        struct dvbridge_cm4_coefficients c;
        AVDOVIDmLevel2 *l2=&av_dovi_get_ext(m,1)->l2;
        const float q=2080.f/4095;
        for(unsigned v=2;v<=3;v++){
            version->l254.dm_version_index=version->dvbridge_original_bytes[1]=v;
            for(unsigned active=0;active<2;active++){
                l2->trim_slope=active?2304:2048;
                l2->ms_weight=active?3072:-1;
                assert(cb1_player_led_prepare_options(&ref,&c,&policy,m,bytes,false,true,false));
                assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
                assert(p.tone.function==&pl_tone_map_st2094_10 && p.tone.cb1_cm4_pivot);
                assert(p.creative.analysis[2]==2209 && p.tone.input_avg==(float)(2081./4095+64./2048));
                assert(p.creative.applied_levels&(1u<<3));
                assert(!(p.creative.applied_levels&(1u<<2)) && !p.creative.anchor_present);
                assert(!p.creative.l2_detail.num_anchors && p.creative.preserved_levels&(1u<<2));
                assert(pl_tone_map_sample(q,&p.tone)==pl_tone_map_sample(q,&ref.tone));
                const unsigned cinema[]={16,18,21,42};
                for(unsigned j=0;j<4;j++){
                    *av_dovi_get_ext(m,4)=clip_anchor(cinema[j],active?4095:2048);
                    m->num_ext_blocks=5;
                    assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
                    assert(p.creative.cm4_targets==DVBRIDGE_CM4_NO_CONTROLS);
                    assert(p.tone.cb1_cm4_pivot && p.creative.analysis[2]==2209);
                    assert(!p.creative.anchor_present && !p.creative.l2_detail.num_anchors);
                    assert(p.creative.applied_levels==ref.creative.applied_levels);
                    assert(pl_tone_map_sample(q,&p.tone)==pl_tone_map_sample(q,&ref.tone));
                }
                m->num_ext_blocks=4;
            }
        }
        version->l254.dm_version_index=version->dvbridge_original_bytes[1]=1;
        assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
        assert(p.creative.backend==DVBRIDGE_CREATIVE_CM29_COMPATIBILITY && !p.tone.cb1_cm4_pivot);
        assert(p.tone_shape[0]>0 && p.creative.l2_detail.num_anchors);
        assert(!(p.creative.applied_levels&(1u<<3)));
        /* Disabling compatibility leaves the generic ST curve using L3. */
        assert(cb1_player_led_prepare_options(&p,&c,&policy,m,bytes,false,true,false));
        assert(!p.tone.cb1_cm4_pivot && p.tone.input_avg==2209.f/4095);
        *av_dovi_get_ext(m,2)=l3_offsets(2048,2048,2048);
        assert(cb1_player_led_prepare_options(&ref,&c,&policy,m,bytes,false,true,false));
        assert(!(ref.creative.applied_levels&(1u<<3)));
        assert(pl_tone_map_sample(q,&p.tone)<pl_tone_map_sample(q,&ref.tone));
        assert(p.creative.applied_levels&(1u<<3));
        /* No L2 block. Both averages on a generic knee plateau are equivalent. */
        const AVDOVIDmData l2_block=*av_dovi_get_ext(m,1);
        *av_dovi_get_ext(m,1)=*version;
        m->num_ext_blocks=3;
        for(unsigned j=0;j<3;j++){
            av_dovi_get_ext(m,0)->l1.avg_pq=(unsigned[]){10,2081,3200}[j];
            *av_dovi_get_ext(m,2)=l3_offsets(2048,2048,2112);
            assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
            assert(!p.tone.cb1_cm4_pivot && !!(p.creative.applied_levels&(1u<<3))==(j==1));
            *av_dovi_get_ext(m,2)=l3_offsets(2048,2048,2048);
            assert(cb1_player_led_prepare(&ref,&c,&policy,m,bytes,false));
            assert((pl_tone_map_sample(q,&p.tone)!=pl_tone_map_sample(q,&ref.tone))==(j==1));
        }
        av_dovi_get_ext(m,0)->l1.avg_pq=2081;
        *av_dovi_get_ext(m,1)=l2_block;
        m->num_ext_blocks=4;
        *av_dovi_get_ext(m,2)=l3_offsets(2048,2048,2112);
        /* Auto 2 pads a legacy source without a typed version. */
        version->l254.dm_version_index=0;
        version->dvbridge_original_bytes[1]=2;
        assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
        assert(p.creative.anchor_present && p.creative.l2_detail.num_anchors);
        version->l254.dm_version_index=version->dvbridge_original_bytes[1]=2;
        *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,2081,1229}};
        *av_dovi_get_ext(m,2)=l3_offsets(2048,1007,1434);
        assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
        assert(p.creative.analysis_valid && !p.creative.analysis[1] && !p.creative.analysis[2]);
        assert(p.tone.function==&pl_tone_map_clip && !p.creative.anchor_present);
        const AVDOVIDmData compat=*av_dovi_get_ext(m,1);
        *av_dovi_get_ext(m,1)=clip_anchor(49,2048);
        assert(cb1_player_led_prepare(&ref,&c,&policy,m,bytes,false));
        assert(ref.creative.analysis_valid && ref.creative.backend==DVBRIDGE_CREATIVE_CM4);
        assert(!memcmp(ref.creative.analysis,p.creative.analysis,sizeof(p.creative.analysis)));
        m->num_ext_blocks=3;
        assert(cb1_player_led_prepare(&ref,&c,&policy,m,bytes,false));
        assert(ref.creative.analysis_valid && !ref.creative.analysis[1]);
        m->num_ext_blocks=4;
        /* At and below -0.5 PQ12 the corrected maximum remains unusable. */
        for(int i=-1;i<=1;i++){
            *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,2047+2*i,1229}};
            *av_dovi_get_ext(m,2)=l3_offsets(2048,1024-i,1434);
            assert(cb1_player_led_prepare(&ref,&c,&policy,m,bytes,false));
            assert(ref.creative.analysis[1]==(i>0?0:2047+2*i));
        }
        *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,2081,1229}};
        *av_dovi_get_ext(m,1)=compat;
        *av_dovi_get_ext(m,2)=l3_offsets(2048,1006,1434);
        assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
        assert(p.creative.analysis[1]==2081 && p.creative.anchor_present);
        *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,3696,2081}};
        *av_dovi_get_ext(m,2)=l3_offsets(2048,2048,2112);
    }
    av_free(m);
}

static void player_led_peak_order(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    m->num_ext_blocks=5;
    const unsigned peaks[]={50,100,150,200,300,600,1000,2600};
    const float probe=pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,100);
    for(unsigned route=0;route<2;route++){
        struct dvbridge_policy policy={.revision=1,
            .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
        struct cb1_hdr10_expert_plan p;
        struct dvbridge_cm4_coefficients c;
        *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={12,3849,2290}};
        for(unsigned i=0;i<sizeof(peaks)/sizeof(*peaks);i++){
            policy.tv.peak_nits=peaks[i];
            float lut[1024],ref[1024];
            /* #339 V6. Change the peak via L8 Clip, then via L3 alone. */
            for(unsigned j=0;j<3;j++){
                *av_dovi_get_ext(m,1)=l3_offsets(2219,j==2?2171:2048,2048);
                for(int k=0;k<3;k++)
                    *av_dovi_get_ext(m,k+2)=clip_anchor((int[]){1,28,49}[k],j==1?4095:2048);
                assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
                assert(p.tone.cb1_cm4_pivot && p.tone.input_avg==2290.f/4095);
                assert(p.scene.max_pq==(j?4095:3849));
                const float y=pl_tone_map_sample(probe,&p.tone);
                assert(!p.shadow_offset && p.tone.cb1_cm4_min_pq==354);
                double expected=reference_cm4(probe,(j?4095:3849)/4095.,p.tone.output_max,
                                              2290./4095,354./4095);
                assert(fabs(y-expected)<5e-7);
                if(j){
                    pl_tone_map_generate(j==1?ref:lut,&p.tone);
                    if(j==2)assert(!memcmp(ref,lut,sizeof(lut)));
                }
            }
        }
        /* Once the floor reaches the pivot displacement, raising it has no effect. */
        m->num_ext_blocks=3;
        policy.tv.peak_nits=50;
        *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={1000,4095,2290}};
        *av_dovi_get_ext(m,1)=l3_offsets(2176,2048,2048);
        AVDOVIDmData *trim=av_dovi_get_ext(m,2);
        *trim=clip_anchor(49,2048);
        assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
        assert(p.tone.cb1_cm4_min_pq==1256 && !p.shadow_offset && !(p.creative.applied_levels&(1u<<3)));
        policy.tv.peak_nits=1000;
        policy.expert_black_nits=.005;
        *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,2081,10}};
        *av_dovi_get_ext(m,1)=l3_offsets(2048,2048,2049);
        trim->l8.target_mid_contrast=3072;
        trim->dvbridge_original_bytes[10]=192;
        assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
        assert(p.mid_contrast_bias && !(p.creative.applied_levels&(1u<<3)));
        m->num_ext_blocks=5;
    }
    av_free(m);
}

static void player_led_l3_progression(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    m->num_ext_blocks=3;
    *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={12,3849,2290}};
    *av_dovi_get_ext(m,2)=clip_anchor(1,2048);
    const unsigned words[]={0,903,1296,1648,2048,2443,2672,2951,4095};
    const unsigned means[]={354,354,786,1490,2290,3080,3538,3849,3849};
    const double targets[]={600,1000,2484.752,2600};
    for(unsigned route=0;route<2;route++)for(unsigned k=0;k<sizeof(targets)/sizeof(*targets);k++){
        const struct dvbridge_policy policy={.revision=1,
            .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={targets[k],DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
        for(unsigned i=0;i<sizeof(words)/sizeof(words[0]);i++){
            *av_dovi_get_ext(m,1)=l3_offsets(2219,2048,words[i]);
            struct cb1_hdr10_expert_plan p;
            struct dvbridge_cm4_coefficients c;
            assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
            assert(p.tone.function==&pl_tone_map_st2094_10 && p.scene.max_pq==3849);
            const double mean=v6_mean(words[i]);
            assert(p.tone.cb1_cm4_pivot && p.tone.input_avg==(float)mean);
            assert(p.creative.analysis[2]==means[i] && p.tone.constants.knee_adaptation==.4f);
            assert(p.tone.input_max==(float)fmax(3849./4095,mean));
            /* L8 retains bounded PQ12 statistics. Only the tone curve sees
             * the full mean, including the fractional signed L3 offset. */
            *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={354,3849,means[i]}};
            *av_dovi_get_ext(m,1)=l3_offsets(2048,2048,2048);
            struct cb1_hdr10_expert_plan ref;
            assert(cb1_player_led_prepare(&ref,&c,&policy,m,bytes,false));
            float lut[1024],native[1024];
            assert(p.tone.lut_size==1024 && ref.tone.lut_size==1024);
            pl_tone_map_generate(lut,&p.tone);
            pl_tone_map_generate(native,&ref.tone);
            assert((!memcmp(lut,native,sizeof(lut)))==(words[i]==2048));
            for(unsigned j=0;j<1024;j++){
                double x=fmax(3849./4095,mean)*j/1023;
                assert(fabs(lut[j]-reference_cm4(x,3849./4095,p.tone.output_max,mean,354./4095))<5e-7);
            }
            for(unsigned j=1;j<1024;j++)assert(lut[j]>=lut[j-1] && lut[j]<=p.tone.output_max);
            *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={12,3849,2290}};
        }
    }
    av_free(m);
}

static void player_led_clip_sign(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    m->num_ext_blocks=3;
    *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,3079,2851}};
    *av_dovi_get_ext(m,1)=l3_offsets(2048,2048,2162);
    for(unsigned route=0;route<2;route++){
        const struct dvbridge_policy policy={.revision=1,
            .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
        for(unsigned word=2047;word<=2049;word++){
            *av_dovi_get_ext(m,2)=clip_anchor(48,word);
            struct cb1_hdr10_expert_plan p;
            struct dvbridge_cm4_coefficients c;
            assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
            assert(p.creative.analysis[1]==3079 && p.creative.analysis[2]==3079);
            /* A saturated L3 mean cannot cancel a negative Clip word. */
            assert(p.scene.max_pq==3079+word-2048);
            assert(!!(p.creative.l8_coverage.applied&(1u<<7))==(word!=2048));
            av_dovi_get_ext(m,0)->l1=(AVDOVIDmLevel1){12,3849,2290};
            *av_dovi_get_ext(m,1)=l3_offsets(2219,2048,2951);
            assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
            assert(p.scene.max_pq==3849+word-2048);
            assert(p.tone.input_max==(word<2048?4094.f/4095:1));
            assert(p.tone.input_avg==p.tone.input_max);
            assert(!!(p.creative.l8_coverage.applied&(1u<<7))==(word<2048));
            av_dovi_get_ext(m,0)->l1=(AVDOVIDmLevel1){0,3079,2851};
            *av_dovi_get_ext(m,1)=l3_offsets(2048,2048,2162);
        }
    }
    av_free(m);
}

static void player_led_l3_average_limits(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    m->num_ext_blocks=3;
    *av_dovi_get_ext(m,2)=clip_anchor(1,2048);
    struct dvbridge_policy policy={.revision=1,.mode=DVBRIDGE_MODE_HDR10_EXPERT,
        .tv={775,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
    for(unsigned route=0;route<2;route++){
        policy.mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT;
        struct cb1_hdr10_expert_plan p;
        struct dvbridge_cm4_coefficients c;
        *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={12,3849,2290}};
        for(unsigned word=2171;word<=2173;word++){
            *av_dovi_get_ext(m,1)=l3_offsets(2219,word,2048);
            assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
            assert(p.creative.analysis[0]==354 && p.creative.analysis[1]==4095);
            assert(p.creative.analysis[2]==2290 && !p.shadow_offset && p.tone.cb1_cm4_min_pq==354);
            assert(p.tone.function==&pl_tone_map_st2094_10);
        }
        *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,4094,2048}};
        *av_dovi_get_ext(m,1)=l3_offsets(2048,2049,1049);
        assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
        assert(p.creative.analysis[1]==4095 && p.creative.analysis[2]==50);
        *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={12,3849,2290}};
        for(unsigned i=0;i<2;i++){
            *av_dovi_get_ext(m,1)=l3_offsets(2219,2048,i?2951:903);
            assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
            assert(p.creative.analysis[0]==354 && p.creative.analysis[1]==3849);
            assert(p.creative.analysis[2]==(i?3849:354));
            assert(p.creative.applied_levels&(1u<<3));
            assert(!p.shadow_offset && p.tone.cb1_cm4_min_pq==354 && p.tone.function==&pl_tone_map_st2094_10);
        }
        *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,3849,2290}};
        *av_dovi_get_ext(m,1)=l3_offsets(2048,2048,0);
        assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
        assert(!p.creative.analysis[2] && p.tone.input_avg_present);
        assert(p.tone.constants.knee_default==0.4f);
        assert(!p.tone.input_avg && p.tone.cb1_cm4_pivot);
        const float bounded=pl_tone_map_sample(.5f,&p.tone);
        av_dovi_get_ext(m,0)->l1.avg_pq=0;
        *av_dovi_get_ext(m,1)=l3_offsets(2048,2048,2048);
        assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
        assert(p.tone.input_avg_present && !p.tone.input_avg);
        const float black=pl_tone_map_sample(.5f,&p.tone);
        assert(p.tone.cb1_cm4_pivot && bounded==black);
        av_dovi_get_ext(m,0)->l1.avg_pq=1;
        assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
        assert(p.tone.input_avg_present && p.tone.input_avg>0);
        assert(fabs(black-reference_cm4(.5,3849./4095,p.tone.output_max,0,0))<5e-7);
        assert(fabs(pl_tone_map_sample(.5f,&p.tone)-
                    reference_cm4(.5,3849./4095,p.tone.output_max,1./4095,0))<5e-7);

        *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,2081,1229}};
        *av_dovi_get_ext(m,1)=l3_offsets(2048,2048,2112);
        assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
        assert(p.tone.function==&pl_tone_map_clip && !(p.creative.applied_levels&(1u<<3)));
        *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,3079,1229}};
        *av_dovi_get_ext(m,1)=l3_offsets(2048,1800,2048);
        assert(cb1_player_led_prepare(&p,&c,&policy,m,bytes,false));
        assert(p.tone.function==&pl_tone_map_clip && (p.creative.applied_levels&(1u<<3)));
    }
    av_free(m);
}

static void player_led_optional_levels(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    const AVDOVIDmData l1={.level=1,.l1={0,3500,1800}};
    const AVDOVIDmData l2={.level=2,.l2={.target_max_pq=3079,.trim_slope=2240,
        .trim_offset=2048,.trim_power=2048,.trim_chroma_weight=2048,
        .trim_saturation_gain=2048,.ms_weight=-1}};
    const AVDOVIDmData l6={.level=6,.l6={2000,50,1000,350}};
    for (unsigned route=0;route<2;route++){
        const struct dvbridge_policy policy={.revision=1,
            .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
        struct cb1_hdr10_expert_plan plan;
        struct dvbridge_cm4_coefficients cm4;
        m->num_ext_blocks=3;
        *av_dovi_get_ext(m,0)=l1;
        *av_dovi_get_ext(m,1)=l2;
        *av_dovi_get_ext(m,2)=l6;
        assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
        float clean=pl_tone_map_sample(.5,&plan.tone);
        const uint64_t original=plan.creative.source_hash;
        assert(cb1_player_led_prepare_options(&plan,&cm4,&policy,m,bytes,false,true,false));
        assert(plan.creative.source_hash==original && !plan.creative.l2_coverage.applied);
        m->num_ext_blocks=6;
        *av_dovi_get_ext(m,3)=l1;
        *av_dovi_get_ext(m,4)=l2;
        *av_dovi_get_ext(m,5)=l6;
        assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
        assert(pl_tone_map_sample(.5,&plan.tone)==clean);
        assert(plan.source.color.hdr.max_luma==2000);
        av_dovi_get_ext(m,4)->l2.target_max_pq=0;
        assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
        assert(pl_tone_map_sample(.5,&plan.tone)==clean);
        av_dovi_get_ext(m,2)->l6.max_luminance=0;
        av_dovi_get_ext(m,5)->l6.max_luminance=0;
        assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
        assert(fabs(plan.source.color.hdr.max_luma-2000)>1);
        av_dovi_get_ext(m,3)->l1.avg_pq=1900;
        assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
        assert(!plan.creative.analysis_valid);
    }
    av_free(m);
}

static void player_led_missing_and_black_scene(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    for(unsigned route=0;route<2;route++){
        const struct dvbridge_policy policy={.revision=1,
            .mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT,
            .tv={1000,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
        struct cb1_hdr10_expert_plan missing,black;
        struct dvbridge_cm4_coefficients cm4;
        *av_dovi_get_ext(m,0)=clip_anchor(49,2304);
        m->num_ext_blocks=1;
        assert(cb1_player_led_prepare(&missing,&cm4,&policy,m,bytes,false));
        assert(missing.tone.function==&pl_tone_map_st2094_10);
        assert(!missing.tone.input_avg_present);
        assert(missing.creative.l8_coverage.present&(1u<<7));
        assert(!(missing.creative.l8_coverage.applied&(1u<<7)));
        *av_dovi_get_ext(m,1)=(AVDOVIDmData){.level=1};
        m->num_ext_blocks=2;
        assert(cb1_player_led_prepare(&black,&cm4,&policy,m,bytes,false));
        assert(black.tone.input_avg_present && black.creative.analysis_valid);
        assert(black.tone.function==&pl_tone_map_clip);
        assert(pl_tone_map_sample(0,&black.tone)==0);
    }
    av_free(m);
}

static void player_led_preserves_l3_when_minimum_is_below_black(void)
{
    size_t bytes;
    AVDOVIMetadata *m = expert_fixture(&bytes, false);
    AVDOVIDmData *l1 = av_dovi_get_ext(m, 0), *l3 = av_dovi_get_ext(m, 1);
    *l1 = (AVDOVIDmData){.level = 1, .l1 = {0, 3696, 2081}};
    m->num_ext_blocks = 2;
    const struct dvbridge_policy hdr = {
        .revision = 1,
        .mode = DVBRIDGE_MODE_HDR10_EXPERT,
        .tv = {1000, DVBRIDGE_PANEL_OLED, DVBRIDGE_GAMUT_BT2020},
    };
    struct dvbridge_policy lldv = hdr;
    lldv.mode = DVBRIDGE_MODE_PLAYER_LED;
    lldv.lldv_edid_generation = 1;
    lldv.lldv_edid_version = 2;
    const struct pl_raw_primaries *bt2020 = pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020);
    const double xy[] = {bt2020->red.x, bt2020->red.y, bt2020->green.x, bt2020->green.y,
                         bt2020->blue.x, bt2020->blue.y};
    memcpy(lldv.lldv_primaries, xy, sizeof(xy));

    struct cb1_hdr10_expert_plan video, reference;
    struct dvbridge_cm4_coefficients cm4;
    *l3 = l3_offsets(2048, 2048, 2112);
    assert(cb1_hdr10_expert_prepare(&reference, &hdr, m, bytes, false));
    assert(reference.creative.analysis[2] == 2209);

    *l3 = l3_offsets(1984, 2048, 2112);
    assert(cb1_hdr10_expert_prepare(&video, &hdr, m, bytes, false));
    assert(video.creative.analysis[0] == 0 && video.creative.analysis[2] == 2209);
    assert(video.tone.input_avg == reference.tone.input_avg && !video.shadow_offset);
    assert(cb1_player_led_prepare(&video, &cm4, &lldv, m, bytes, false));
    assert(video.creative.analysis[0] == 0 && video.creative.analysis[2] == 2209);
    assert(video.tone.input_avg == reference.tone.input_avg && !video.shadow_offset);
    assert(video.creative.applied_levels & (1u << 3));

    struct dvbridge_creative_plan passthrough;
    assert(dvbridge_creative_resolve(&passthrough, m, bytes, &hdr) != DVBRIDGE_CREATIVE_INVALID);
    assert(!passthrough.analysis_valid); /* The HDR10+ metadata builder uses this resolver. */

    *l3 = l3_offsets(1984, 2048, 2048);
    assert(cb1_player_led_prepare(&video, &cm4, &lldv, m, bytes, false));
    assert(!video.shadow_offset && !(video.creative.applied_levels & (1u << 3)));

    *l3 = l3_offsets(1984, 2304, 2112);
    assert(cb1_hdr10_expert_prepare(&video, &hdr, m, bytes, false));
    assert(video.creative.analysis[1] == 4095 && video.creative.analysis[2] == 2209);
    assert(video.creative.applied_levels & (1u << 3));

    /* Crossed endpoints must still fall back to the original analysis. */
    *l3 = l3_offsets(4095, 2048, 2112);
    assert(cb1_hdr10_expert_prepare(&video, &hdr, m, bytes, false));
    assert(video.creative.analysis[1] == 3696 && video.creative.analysis[2] == 2081);
    assert(!(video.creative.applied_levels & (1u << 3)));

    *l3 = l3_offsets(1984, 2048, 2112);
    l1->l1.min_pq = 100;
    assert(cb1_player_led_prepare(&video, &cm4, &lldv, m, bytes, false));
    assert(video.creative.analysis[0] == 0 && video.creative.analysis[2] == 2209);
    assert(!video.shadow_offset && video.tone.input_avg == (float)(2081./4095+64./2048));

    const AVDOVIDmData saved = *l3;
    *l3 = (AVDOVIDmData){.level = 2, .l2 = {.target_max_pq = 3079, .trim_slope = 2050,
        .trim_offset = 2048, .trim_power = 2048, .trim_chroma_weight = 2048,
        .trim_saturation_gain = 2048, .ms_weight = -1}};
    *av_dovi_get_ext(m, 2) = saved;
    m->num_ext_blocks = 3;
    assert(cb1_player_led_prepare(&video, &cm4, &lldv, m, bytes, false));
    assert(video.creative.backend == DVBRIDGE_CREATIVE_CM29_COMPATIBILITY);
    assert(video.creative.analysis[0] == 100 && video.creative.analysis[2] == 2081);
    assert(!(video.creative.applied_levels & (1u << 3)));
    av_free(m);
}

static bool prepare_l6_test_route(struct cb1_hdr10_expert_plan *plan,
    struct dvbridge_cm4_coefficients *cm4,const struct dvbridge_policy *policy,
    const AVDOVIMetadata *metadata,size_t bytes)
{
    return policy->mode==DVBRIDGE_MODE_PLAYER_LED ?
        cb1_player_led_prepare(plan,cm4,policy,metadata,bytes,false) :
        cb1_hdr10_expert_prepare(plan,policy,metadata,bytes,false);
}

static void optional_l6_mastering_range(void)
{
    size_t bytes;
    AVDOVIMetadata *m = expert_fixture(&bytes, false);
    struct dvbridge_policy policy = {
        .revision = 1, .mode = DVBRIDGE_MODE_HDR10_EXPERT,
        .tv = {1000, DVBRIDGE_PANEL_OLED, DVBRIDGE_GAMUT_BT2020}, .expert_black_nits = .005,
    };
    AVDOVIDmData *l6 = av_dovi_get_ext(m, 2);
    struct dvbridge_cm4_coefficients cm4;
    for (unsigned native = 0; native < 2; native++) {
        if (native) {
            policy.mode = DVBRIDGE_MODE_PLAYER_LED;
            policy.lldv_edid_generation = 1;
            policy.lldv_edid_version = 2;
            const double xy[] = {.708, .292, .170, .797, .131, .046};
            memcpy(policy.lldv_primaries, xy, sizeof(xy));
        }
        m->num_ext_blocks = 2;
        struct cb1_hdr10_expert_plan expected, actual;
        assert(prepare_l6_test_route(&expected, &cm4, &policy, m, bytes));

        m->num_ext_blocks = 3;
        *l6 = (AVDOVIDmData){.level = 6, .l6 = {.max_cll = 1200, .max_fall = 400}};
        assert(prepare_l6_test_route(&actual, &cm4, &policy, m, bytes));
        assert(actual.source.color.hdr.max_luma == expected.source.color.hdr.max_luma);
        assert(actual.tone.function == expected.tone.function &&
               actual.tone.input_min == expected.tone.input_min &&
               actual.tone.input_max == expected.tone.input_max &&
               actual.tone.input_avg == expected.tone.input_avg &&
               actual.tone.output_min == expected.tone.output_min &&
               actual.tone.output_max == expected.tone.output_max);
        assert(actual.signal.max_luminance == 1000 && actual.signal.min_luminance == 50);
        assert(!actual.signal.level6 && !actual.signal.max_cll && !actual.signal.max_fall);

        l6->l6.max_cll = l6->l6.max_fall = 0;
        assert(prepare_l6_test_route(&actual, &cm4, &policy, m, bytes));
        assert(actual.source.color.hdr.max_luma == expected.source.color.hdr.max_luma);

        l6->l6.min_luminance = 10000;
        l6->l6.max_luminance = 1;
        assert(prepare_l6_test_route(&actual, &cm4, &policy, m, bytes));
        assert(actual.source.color.hdr.max_luma == expected.source.color.hdr.max_luma);
        l6->l6.max_luminance = 0;
        assert(prepare_l6_test_route(&actual, &cm4, &policy, m, bytes));
        assert(actual.source.color.hdr.max_luma == expected.source.color.hdr.max_luma);
        l6->l6.min_luminance = 50;
        assert(prepare_l6_test_route(&actual, &cm4, &policy, m, bytes));
        assert(actual.source.color.hdr.max_luma == expected.source.color.hdr.max_luma);
        l6->l6.max_luminance = 10001;
        assert(prepare_l6_test_route(&actual, &cm4, &policy, m, bytes));
        assert(actual.source.color.hdr.max_luma == expected.source.color.hdr.max_luma);
        l6->l6.max_luminance = 4000;
        assert(prepare_l6_test_route(&actual, &cm4, &policy, m, bytes));
        assert(actual.source.color.hdr.max_luma == 4000);
        assert(actual.tone.function == expected.tone.function &&
               actual.tone.input_min == expected.tone.input_min &&
               actual.tone.input_max == expected.tone.input_max &&
               actual.tone.input_avg == expected.tone.input_avg &&
               actual.tone.output_min == expected.tone.output_min &&
               actual.tone.output_max == expected.tone.output_max);
        l6->l6.min_luminance = l6->l6.max_luminance = 0;
        *av_dovi_get_ext(m, 3) = *l6;
        m->num_ext_blocks = 4;
        assert(prepare_l6_test_route(&actual, &cm4, &policy, m, bytes));
        assert(actual.source.color.hdr.max_luma == expected.source.color.hdr.max_luma);
    }
    av_free(m);
}

static void l2_preserves_authored_endpoint(void)
{
    size_t bytes;
    AVDOVIMetadata *m=expert_fixture(&bytes,false);
    AVDOVIColorMetadata *color=av_dovi_get_color(m);
    AVDOVIDmData *trim=av_dovi_get_ext(m,1);
    m->num_ext_blocks=2;
    struct dvbridge_policy policy={.revision=1,.mode=DVBRIDGE_MODE_HDR10_EXPERT,
        .tv={600,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020}};
    const struct { double nits; unsigned pq; } targets[]={{600,2851},{1000,3079},{2000,3388},{4000,3696}};
    for (unsigned route=0;route<2;route++) {
        policy.mode=route?DVBRIDGE_MODE_PLAYER_LED:DVBRIDGE_MODE_HDR10_EXPERT;
        for (unsigned t=0;t<sizeof(targets)/sizeof(targets[0]);t++) {
            const unsigned pq=targets[t].pq;
            *trim=(AVDOVIDmData){.level=2,.l2={.target_max_pq=pq,.trim_slope=3072,
                .trim_offset=2048,.trim_power=2048,.trim_chroma_weight=2048,
                .trim_saturation_gain=2048,.ms_weight=2990}};
            color->source_max_pq=pq;
            struct cb1_hdr10_expert_plan plan;
            struct dvbridge_cm4_coefficients cm4;
            policy.tv.peak_nits=targets[t].nits;
            assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
            assert(plan.creative.codes[0]==3072);
            assert(plan.creative.l2_detail.state==DVBRIDGE_DETAIL_NUMERIC);
            assert(plan.creative.l2_detail.code==2990);

            policy.tv.peak_nits=targets[t].nits*1.01;
            assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
            assert(plan.creative.codes[0]==3072);
            assert(plan.creative.l2_detail.state==DVBRIDGE_DETAIL_UNRESOLVED);
            color->source_max_pq=pq-10;
            assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
            assert(plan.creative.codes[0]==3072);
            color->source_max_pq=pq+60;
            assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
            assert(plan.creative.codes[0]>2048 && plan.creative.codes[0]<3072);

            trim->l2.ms_weight=-1;
            color->source_max_pq=pq;
            policy.tv.peak_nits=targets[t].nits;
            assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
            assert(plan.creative.codes[0]==3072);
            assert(plan.creative.l2_detail.state==DVBRIDGE_DETAIL_SENTINEL);
        }

        // Two adjacent authored targets still interpolate with continuous weights.
        policy.tv.peak_nits=600;
        color->source_max_pq=3079;
        trim->l2.target_max_pq=2851;
        trim->l2.ms_weight=2990;
        AVDOVIDmData *upper=av_dovi_get_ext(m,2);
        *upper=*trim;
        upper->l2.target_max_pq=2852;
        upper->l2.trim_slope=1536;
        m->num_ext_blocks=3;
        struct cb1_hdr10_expert_plan plan;
        struct dvbridge_cm4_coefficients cm4;
        assert(cb1_player_led_prepare(&plan,&cm4,&policy,m,bytes,false));
        assert(plan.creative.target_pq>2851 && plan.creative.target_pq<2852);
        const double expected=3072+(1536-3072)*(plan.creative.target_pq-2851);
        assert(fabs(plan.creative.codes[0]-expected)<1e-6);
        assert(plan.creative.l2_detail.state==DVBRIDGE_DETAIL_NUMERIC);
        assert(plan.creative.l2_detail.num_anchors==1);
        m->num_ext_blocks=2;
    }
    av_free(m);
}

int main(void)
{
    l2_preserves_authored_endpoint();
    optional_l6_mastering_range();
    player_led_effective_scene();
    player_led_analysis_without_l8();
    player_led_peak_order();
    player_led_l3_progression();
    player_led_l3_average_limits();
    player_led_optional_levels();
    player_led_missing_and_black_scene();
    player_led_preserves_l3_when_minimum_is_below_black();
    player_led_plan();
    check_scene_saturation();
    check_scene_clip();
    check_mid_contrast_inputs();
    check_pq_boundary();
    check_empty_contrast_range();
    player_led_clip_sign();
    l9_equivalent_primaries();
    l10_equivalent_primaries();
    player_led_l10_edid_cell();
    home_reference_colour();
    neutral_master_position();
    player_led_effective_controls();
    player_led_clip();
    home_reference_interpolation();
    home_display_targets();
    custom_wide_gamut_targets();
    player_led_target_groups();
    player_led_master_grade();
    player_led_colour_controls();
    player_led_hdr_aliases();
    player_led_preset_aliases();
    player_led_colour_ties();
    player_led_low_hdr_target();
    struct dvbridge_policy policy={.revision=1,.mode=DVBRIDGE_MODE_HDR10_EXPERT,
        .tv={600,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_BT2020},.expert_black_nits=.005};
    for(unsigned residual=0;residual<2;residual++){
        size_t bytes;AVDOVIMetadata *m=expert_fixture(&bytes,residual);
        void *saved=av_memdup(m,bytes);assert(saved);
        struct cb1_hdr10_expert_plan p;
        assert(cb1_hdr10_expert_prepare(&p,&policy,m,bytes,residual));
        assert(p.source.repr.dovi==&p.source.dovi);
        assert(p.tone.input_scaling==PL_HDR_PQ && p.tone.output_scaling==PL_HDR_PQ);
        assert(p.tone.function==&pl_tone_map_st2094_10 && p.tone.lut_size==1024);
        assert(fabs(pl_hdr_rescale(PL_HDR_PQ,PL_HDR_NITS,p.tone.output_min)-.005)<1e-6);
        assert(p.target.hdr.min_luma==PL_COLOR_HDR_BLACK);
        assert(p.signal.max_luminance==600 && p.signal.min_luminance==50);
        assert(!p.signal.max_cll && !p.signal.max_fall && !p.signal.level6);
        assert(p.source.color.hdr.max_pq_y==0 && p.source.color.hdr.avg_pq_y==0);
        assert(p.creative.analysis[1]==3079 && !(p.creative.applied_levels&(1u<<3)));
        assert(!memcmp(m,saved,bytes));
        if(residual){
            struct cb1_hdr10_expert_plan before=p;
            assert(!cb1_hdr10_expert_prepare(&p,&policy,m,bytes,false));
            assert(!memcmp(&p,&before,sizeof(p)));
        }
        const double invalid[]={49.9,10000.1,NAN,INFINITY};
        for(unsigned i=0;i<4;i++){
            policy.tv.peak_nits=invalid[i];
            assert(!cb1_hdr10_expert_prepare(&p,&policy,m,bytes,residual));
        }
        policy.tv.peak_nits=600;
        av_dovi_get_ext(m,0)->level=0;
        memcpy(saved,m,bytes);
        assert(cb1_hdr10_expert_prepare(&p,&policy,m,bytes,residual));
        assert(!p.creative.l1_present && p.tone.input_avg==0);
        assert(!memcmp(m,saved,bytes));
        *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,0,0}};
        assert(cb1_hdr10_expert_prepare(&p,&policy,m,bytes,residual));
        assert(p.creative.l1_present && p.creative.reason!=DVBRIDGE_CREATIVE_STATIC_UNUSABLE_L1);
        assert(p.tone.function==&pl_tone_map_clip && p.tone.input_avg==0);
        *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={0,3079,1500}};
        av_free(saved);av_free(m);
    }
    puts("PASS Expert plan, native curve, derived HDR10 and required FEL pairing");
}
