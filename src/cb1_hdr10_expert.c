/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Public player-led policy, not the proprietary Dolby content mapper. */
#include "cb1_hdr10_expert.h"
#include "dvbridge_metadata_bounds.h"
#include <libplacebo/shaders/custom.h>
#include <libavutil/dovi_meta.h>
#include <float.h>
#include <math.h>

static double nits(double code)
{
    double v=pow(code/4095.0,32.0/2523);
    return 10000*pow(fmax(v-3424.0/4096,0)/(2413.0/128-(2392.0/128)*v),16384.0/2610);
}

struct pl_raw_primaries cb1_display_primaries(const struct dvbridge_policy *policy)
{
    if(policy->lldv_edid_version){
        const double *xy=policy->lldv_primaries;
        return (struct pl_raw_primaries){.red={xy[0],xy[1]},.green={xy[2],xy[3]},
            .blue={xy[4],xy[5]},.white={.3127,.3290}};
    }
    return *pl_raw_primaries_get(policy->tv.gamut==DVBRIDGE_GAMUT_BT709?PL_COLOR_PRIM_BT_709:
        policy->tv.gamut==DVBRIDGE_GAMUT_P3_D65?PL_COLOR_PRIM_DISPLAY_P3:PL_COLOR_PRIM_BT_2020);
}

static double pq_from_nits(double luminance)
{
    double v=pow(luminance/10000,2610.0/16384);
    return pow((3424.0/4096+(2413.0/128)*v)/(1+(2392.0/128)*v),2523.0/32);
}

float cb1_hdr10_expert_ceiling(const struct dvbridge_policy *policy)
{
    double ceiling=pq_from_nits(policy->tv.peak_nits);
    if(policy->expert_output_bits){
        unsigned span=policy->expert_output_limited ? 219u<<(policy->expert_output_bits-8) :
            (1u<<policy->expert_output_bits)-1;
        ceiling=floor(span*ceiling)/span;
    }
    float result=ceiling;
    return result>ceiling?nextafterf(result,0):result;
}

static void player_led_trims(struct dvbridge_creative_plan *p,
                             struct dvbridge_cm4_coefficients *cm4)
{
    *cm4=(struct dvbridge_cm4_coefficients){0};
    if(!dvbridge_creative_cm4_coefficients(cm4,p)){
        /* Chroma Weight is inside the L2 saturation exponent. */
        if(p->codes[0]==2048 && p->codes[1]==2048 && p->codes[2]==2048 && p->codes[4]==2048){
            p->applied_levels&=~(1u<<2);
            p->l2_coverage.applied=0;
            p->l2_coverage.preserved=p->l2_coverage.present;
        }
        return;
    }
    p->status=DVBRIDGE_CREATIVE_READY;
    p->backend=DVBRIDGE_CREATIVE_CM4;
    p->reason=cm4->detail_mix ? DVBRIDGE_CREATIVE_SPATIAL_UNQUALIFIED : DVBRIDGE_CREATIVE_OK;
    p->applied_levels&=~(1u<<2);
    /* Field coverage describes supported stages. Report only active
     * controls to the player. Detail is confirmed after the spatial pass. */
    unsigned active=0;
    if(cm4->sop[0]!=1)active|=1u<<0;
    if(cm4->sop[1]!=0)active|=1u<<1;
    if(cm4->sop[2]!=1)active|=1u<<2;
    if(cm4->chroma_base!=1)active|=1u<<3;
    if(cm4->saturation_gain!=1)active|=1u<<4;
    p->l2_coverage.applied=0;
    p->l2_coverage.preserved=p->l2_coverage.present;
    /* Pointwise HDR controls: slope through saturation, mid contrast and clip. */
    p->l8_coverage.applied=p->l8_coverage.present&active;
    for(unsigned i=0;i<5;i++)p->codes[i]=2048;
}

static struct pl_tone_map_params scene_tone(double peak,float black_pq,double maximum,
                                             unsigned average,bool analysis)
{
    const bool compressed=nits(maximum)>peak;
    const float source=maximum/4095.f;
    float target=pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,peak);
    /* Preserve the decision in nits across float PQ rounding. Clip requires
     * equal bounds and even the smallest compression needs a positive span. */
    if(compressed && target>=source)
        target=fminf(pq_from_nits(peak),nextafterf(source,0));
    const float upper=compressed?source:target;
    return (struct pl_tone_map_params){
        .function=compressed?&pl_tone_map_st2094_10:&pl_tone_map_clip,
        .constants={PL_TONE_MAP_CONSTANTS},.input_scaling=PL_HDR_PQ,.output_scaling=PL_HDR_PQ,
        /* Both families map the same display-adapted domain. This is not
         * authored source minimum metadata. As compression vanishes, the
         * curve therefore tends to the same max(L,B) as native clip. */
        .input_min=black_pq,.input_max=upper,
        .input_avg=fminf(average/4095.f,upper),.input_avg_present=analysis,
        .output_min=black_pq,.output_max=target,.lut_size=compressed?1024:4096};
}

static bool contrast_sampled(const struct pl_tone_map_params *t,unsigned minimum,unsigned maximum,
                             float mid,const float shape[3])
{
    const double lo=fmax(t->input_min,minimum/4095.0),hi=maximum/4095.0;
    if(hi<=lo)return false;
    const double avg=fmin(hi,fmax(lo,t->input_avg));
    const double span=(double)t->input_max-t->input_min;
    const size_t last=t->lut_size-1;
    /* A lobe four steps wide contains a sample between 1/4 and 1/2
     * of its radius. There the cubic moves by at least |mid|*radius/8. */
    const double radius=fmax(avg-lo,hi-avg);
    if(radius>=4*span/last && fabs(mid)*radius>4*FLT_EPSILON)return true;
    /* Match cm4_contrast's LUT grid. Test the first interior samples, not
     * the continuous interval, including the lower neighbour for rounding. */
    const size_t first=(lo-t->input_min)*last/span;
    for(size_t i=first;i<=last;i++){
        const double u=(double)i/last;
        const double x=u*t->input_max+(1-u)*t->input_min;
        if(x>=hi)break;
        const double d=x-avg,side=d<0?avg-lo:hi-avg;
        if(!d || fabs(d)>=side)continue;
        if(t->function!=&pl_tone_map_clip || shape[0] || shape[1] || shape[2])return true;
        /* An isolated Mid adjustment must survive storage in the float
         * LUT to justify leaving the direct Clip path. */
        const double w=1-fabs(d)/side,delta=mid*d*w*w;
        const float f=(float)i/last;
        const float node=pl_tone_map_sample(f*t->input_max+(1-f)*t->input_min,t);
        if((float)(node+delta)!=node)return true;
    }
    return false;
}

static unsigned scene_clip(unsigned maximum,unsigned minimum,double strength)
{
    /* A negative Clip cannot raise a degenerate scene bound. */
    const double lower = fmin(maximum, minimum + 1.0);
    /* cm4_decode stores (word - 2048) / (4 * 2048). */
    const double adjusted = maximum + 8192.0 * strength;
    return lround(fmin(4095, fmax(lower, adjusted)));
}

static bool prepare(struct cb1_hdr10_expert_plan *out,struct dvbridge_cm4_coefficients *cm4,
    const struct dvbridge_policy *policy,const void *metadata,size_t bytes,bool paired,bool disable_l2,bool base_replaced)
{
    if(!out || !policy || policy->mode!=DVBRIDGE_MODE_HDR10_EXPERT ||
       dvbridge_policy_validate(policy)!=DVBRIDGE_POLICY_VALID)return false;
    struct cb1_hdr10_expert_plan p={0};
    enum dvbridge_creative_status status=
        dvbridge_creative_resolve_display_curve(&p.creative,metadata,bytes,policy,disable_l2);
    if(status==DVBRIDGE_CREATIVE_INVALID || status==DVBRIDGE_CREATIVE_UNSUPPORTED ||
       !dvbridge_map_color(&p.source,metadata,bytes,paired))return false;
    p.source.dovi.cb1_signal_pq=true;
    const AVDOVIColorMetadata *color=av_dovi_get_color(metadata);
    const AVDOVIMetadata *m=metadata;
    float mastering_peak=dvbridge_authored_mastering_peak(m);
    p.creative.applied_levels&=~((1u<<1)|(1u<<3)|(1u<<8));
    player_led_trims(&p.creative,cm4);
    const bool scene_saturation=!base_replaced && p.creative.backend==DVBRIDGE_CREATIVE_CM4 &&
        cm4->saturation_gain!=1;
    /* Compatibility L2 is authored against the original CM2.9 L1.
     * Its derived trim already accounts for the CM4 offset. */
    const bool use_cm4_analysis=p.creative.backend!=DVBRIDGE_CREATIVE_CM29_COMPATIBILITY;
    const AVDOVIDmLevel1 *l1=dvbridge_scene_l1(m);
    bool analysis=l1 && l1->min_pq<=l1->avg_pq &&
        l1->avg_pq<=l1->max_pq && l1->max_pq<=4095;
    if(use_cm4_analysis && p.creative.analysis_valid)analysis=true;
    else{
        p.creative.analysis[0]=analysis?l1->min_pq:0;
        p.creative.analysis[1]=analysis?l1->max_pq:0;
        p.creative.analysis[2]=analysis?l1->avg_pq:0;
        p.creative.analysis_valid=analysis;
        p.creative.curve_mean_pq=p.creative.analysis[2]/4095.f;
    }
    unsigned maximum=analysis?p.creative.analysis[1]:color->source_max_pq;
    unsigned l1_maximum=l1 ? l1->max_pq : 0;
    const unsigned minimum=p.creative.analysis[0];
    const double peak=policy->tv.peak_nits,black=policy->expert_black_nits;
    const float black_pq=black?pl_hdr_rescale(PL_HDR_NITS,PL_HDR_PQ,black):0;
    const float mid=cm4->mid_bias;
    p.creative.l1_present=analysis;
    if(analysis)p.creative.applied_levels|=1u<<1;
    const unsigned unclipped=maximum;
    /* Clip adjusts the scene bound in PQ, before compression. Keep
     * L1/L3 intact and do not apply the control again in linear RGB. */
    if(p.creative.backend==DVBRIDGE_CREATIVE_CM4 && analysis && cm4->clip_strength!=0){
        maximum=scene_clip(maximum,minimum,cm4->clip_strength);
        if(l1)l1_maximum=scene_clip(l1->max_pq,l1->min_pq,cm4->clip_strength);
    }
    /* The mean may extend the tone domain, never the measured L8 interval.
     * Move both bounds by the same Clip delta so a one-word edit cannot
     * discard the extension or cancel a negative Clip. */
    const bool scene_pivot=use_cm4_analysis && analysis && p.creative.authored_cm4_analysis;
    const double mean=p.creative.curve_mean_pq;
    const double extension=scene_pivot && mean>unclipped/4095.f ? mean*4095-unclipped : 0;
    const double curve_max=fmin(4095,maximum+extension);
    const unsigned average=analysis ? fmin(maximum,p.creative.analysis[2]) : 0;
    p.tone=scene_tone(peak,black_pq,curve_max,average,analysis);
    const bool compressed=p.tone.function==&pl_tone_map_st2094_10;
    const float floor=fmaxf(black_pq,minimum/4095.f);
    if(compressed && scene_pivot){
        p.tone.cb1_cm4_pivot=true;
        p.tone.cb1_cm4_min_pq=minimum;
        p.tone.input_avg=fminf(p.tone.input_max,mean);
    }
    if (p.creative.backend == DVBRIDGE_CREATIVE_CM4) {
        /* Preserve the three independent L8 words. A coupled lift already
         * contains its slope compensation in the authored metadata. */
        p.tone_shape[0] = 2 * (cm4->sop[0] - 1);
        p.tone_shape[1] = 2 * cm4->sop[1];
        p.tone_shape[2] = 2 * (cm4->sop[2] - 1);
        cm4->sop[0] = cm4->sop[2] = 1;
        cm4->sop[1] = 0;
        /* An empty scene interval has no contrast lobe. Keep the identity
         * path instead of sampling a redundant tone LUT. */
        if(mid && (!analysis || contrast_sampled(&p.tone,minimum,maximum,mid,p.tone_shape))){
            p.mid_contrast_bias=mid;
            p.creative.l8_coverage.applied|=p.creative.l8_coverage.present&(1u<<6);
        }
        if(unclipped!=maximum){
            bool used=scene_saturation || (compressed && curve_max!=unclipped+extension) || p.mid_contrast_bias;
            if(!used && !compressed && mid){
                const struct pl_tone_map_params before=scene_tone(peak,black_pq,unclipped,
                    p.creative.analysis[2],true);
                used=before.function==&pl_tone_map_st2094_10 ||
                    contrast_sampled(&before,minimum,unclipped,mid,p.tone_shape);
            }else if(!used && !compressed){
                used=nits(unclipped+extension)>peak;
            }
            if(used)p.creative.l8_coverage.applied|=p.creative.l8_coverage.present&(1u<<7);
        }
        p.creative.l8_coverage.preserved = p.creative.l8_coverage.present & ~p.creative.l8_coverage.applied;
        if (p.creative.l8_coverage.applied)
            p.creative.applied_levels |= 1u << 8;
        cm4->clip_strength = 0;
        /* Contrast spans the effective scene, even when it fits below
         * the display peak. The neutral mapper may use a wider LUT. */
        p.scene = (struct pl_cb1_cm4){.active=true, .has_scene_avg=analysis,
            .min_pq=analysis ? p.creative.analysis[0] : 0, .max_pq=maximum};
        cm4->mid_bias = 0;
        cm4->mid_exponent = 1;
    } else {
        for (unsigned i = 0; i < 3; i++)
            p.tone_shape[i] = (p.creative.codes[i] - 2048) / 2048;
    }
    if(!analysis)p.creative.reason=(p.creative.preserved_levels&(1u<<1))?DVBRIDGE_CREATIVE_STATIC_UNUSABLE_L1:DVBRIDGE_CREATIVE_STATIC_MISSING_L1;
    else if(p.creative.reason==DVBRIDGE_CREATIVE_STATIC_UNUSABLE_L1 ||
            p.creative.reason==DVBRIDGE_CREATIVE_STATIC_MISSING_L1)
        p.creative.reason=!p.creative.anchor_present?DVBRIDGE_CREATIVE_NO_ANCHOR:
            p.creative.cm4?DVBRIDGE_CREATIVE_CM4_RENDER_PARTIAL:DVBRIDGE_CREATIVE_OK;
    if(use_cm4_analysis && analysis && l1 && p.creative.l3_present){
        /* Mid Contrast uses the scene range and pivot even without highlight
         * compression. Compare effective bounds after applying the same Clip. */
        const unsigned original_avg=fmin(l1_maximum,l1->avg_pq);
        const bool pivot_changed=average!=original_avg;
        const bool range_changed=maximum!=l1_maximum;
        const float old_floor=fmaxf(black_pq,l1->min_pq/4095.f);
        bool contrast_changed=false;
        if(mid && (range_changed || floor!=old_floor || pivot_changed)){
            const struct pl_tone_map_params old=scene_tone(peak,black_pq,l1_maximum,original_avg,true);
            contrast_changed=(p.mid_contrast_bias ||
                              contrast_sampled(&old,l1->min_pq,l1_maximum,mid,p.tone_shape)) &&
                (range_changed || floor!=old_floor ||
                 fmaxf(floor,p.tone.input_avg)!=fmaxf(old_floor,old.input_avg));
        }
        /* Generic ST also consumes the mean, but only inside its knee window. */
        bool used_pivot=compressed && scene_pivot
            ? fmaxf(black_pq,p.tone.input_avg)!=fmaxf(black_pq,original_avg/4095.f)
            : pivot_changed;
        if(!scene_pivot && compressed && pivot_changed){
            const float span=p.tone.input_max-black_pq;
            const float low=black_pq+span*p.tone.constants.knee_minimum;
            const float high=black_pq+span*p.tone.constants.knee_maximum;
            used_pivot=fmaxf(p.tone.input_avg,original_avg/4095.f)>low &&
                       fminf(p.tone.input_avg,original_avg/4095.f)<high;
        }
        bool shadow_changed=false;
        if(compressed && scene_pivot && floor!=old_floor){
            struct pl_tone_map_params previous=p.tone;
            previous.cb1_cm4_min_pq=l1->min_pq;
            const float edge=fmaxf(floor,old_floor);
            shadow_changed=pl_tone_map_sample(edge,&p.tone)!=pl_tone_map_sample(edge,&previous);
        }
        if((compressed && used_pivot) || shadow_changed || contrast_changed ||
           (range_changed && (compressed || scene_saturation || nits(l1_maximum)>peak)))
            p.creative.applied_levels|=1u<<3;
    }
    p.source.color.hdr.min_luma=PL_COLOR_HDR_BLACK;
    /* L6 may carry content light levels without a mastering range. */
    p.source.color.hdr.max_luma=mastering_peak ? mastering_peak : nits(color->source_max_pq);
    p.source.color.hdr.max_pq_y=p.source.color.hdr.avg_pq_y=0;
    p.source.color.hdr.max_cll=p.source.color.hdr.max_fall=0;
    p.source.color.hdr.prim=p.creative.mastering_primaries_present?p.creative.mastering_primaries:
        *pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020);
    enum pl_color_primaries prim=policy->tv.gamut==DVBRIDGE_GAMUT_BT709?PL_COLOR_PRIM_BT_709:
        policy->tv.gamut==DVBRIDGE_GAMUT_P3_D65?PL_COLOR_PRIM_DISPLAY_P3:PL_COLOR_PRIM_BT_2020;
    p.target=(struct pl_color_space){.primaries=prim,.transfer=PL_COLOR_TRC_LINEAR,
        .hdr={.min_luma=PL_COLOR_HDR_BLACK,.max_luma=peak,.prim=cb1_display_primaries(policy)}};
    /* Descriptor of the virtual rendering reference, not measured MaxCLL/FALL. */
    p.signal=(struct dvbridge_hdr10_metadata){.max_luminance=(unsigned)ceil(peak),
        .min_luminance=(unsigned)llround(black*10000)};
    if(scene_saturation && !cb1_player_led_scene_saturation(&p,cm4))return false;
    *out=p;out->source.repr.dovi=&out->source.dovi;
    return true;
}

bool cb1_hdr10_expert_prepare(struct cb1_hdr10_expert_plan *out,
    const struct dvbridge_policy *policy,const void *metadata,size_t bytes,bool paired)
{
    struct dvbridge_cm4_coefficients cm4;
    return prepare(out,&cm4,policy,metadata,bytes,paired,false,false);
}

bool cb1_player_led_prepare(struct cb1_hdr10_expert_plan *out,
    struct dvbridge_cm4_coefficients *cm4,const struct dvbridge_policy *policy,
    const void *metadata,size_t bytes,bool paired)
{
    return cb1_player_led_prepare_options(out,cm4,policy,metadata,bytes,paired,false,false);
}

bool cb1_player_led_prepare_options(struct cb1_hdr10_expert_plan *out,
    struct dvbridge_cm4_coefficients *cm4,const struct dvbridge_policy *policy,
    const void *metadata,size_t bytes,bool paired,bool disable_l2,bool base_replaced)
{
    if(!cm4 || !policy)return false;
    struct dvbridge_policy mapping=*policy;
    if(mapping.mode==DVBRIDGE_MODE_PLAYER_LED)mapping.mode=DVBRIDGE_MODE_HDR10_EXPERT;
    return prepare(out,cm4,&mapping,metadata,bytes,paired,disable_l2,base_replaced);
}

float cb1_hdr10_expert_linear_cap(const struct dvbridge_policy *policy)
{
    float cap=policy->tv.peak_nits/PL_COLOR_SDR_WHITE;
    if((double)cap*PL_COLOR_SDR_WHITE>policy->tv.peak_nits)cap=nextafterf(cap,0);
    return cap;
}

bool cb1_hdr10_expert_trim(pl_shader shader,const struct dvbridge_creative_plan *plan,
                          enum pl_color_primaries primaries)
{
    if(!shader || !plan || plan->policy.mode!=DVBRIDGE_MODE_HDR10_EXPERT ||
       dvbridge_policy_validate(&plan->policy)!=DVBRIDGE_POLICY_VALID)return false;
    float chroma[2]={plan->codes[3]/4096-.5,plan->codes[4]/4096-.5};
    const struct pl_raw_primaries display=plan->policy.lldv_edid_version ?
        cb1_display_primaries(&plan->policy) : *pl_raw_primaries_get(primaries);
    pl_matrix3x3 xyz=pl_get_rgb2xyz_matrix(&display);
    float luma[3]={xyz.m[1][0],xyz.m[1][1],xyz.m[1][2]};
    float cap=cb1_hdr10_expert_linear_cap(&plan->policy);
    struct pl_shader_var vars[]={
        {.var=pl_var_vec2("expert_chroma"),.data=chroma,.dynamic=true},
        {.var=pl_var_vec3("expert_luma"),.data=luma,.dynamic=true},
        {.var=pl_var_float("expert_cap"),.data=&cap,.dynamic=true}};
    const bool chroma_active=plan->codes[4]!=2048;
    struct pl_custom_shader trim={.input=PL_SHADER_SIG_COLOR,.output=PL_SHADER_SIG_COLOR,
        .variables=vars,.num_variables=3,.description="Expert target-gamut chroma and output volume",
        .prelude=chroma_active?"#define EXPERT_CHROMA\n":"",
        .body=
          "#ifdef EXPERT_CHROMA\n"
          "color.rgb=clamp(color.rgb,0.0,expert_cap);\n"
          "vec3 rgb=color.rgb;float Y=dot(rgb,expert_luma);\n"
          "if(Y>0.0){for(int c=0;c<3;c++){if(rgb[c]>0.0)"
          "color.rgb[c]*=pow((1.0+expert_chroma.x)*rgb[c]/Y,expert_chroma.y);}}\n"
          "#endif\n"
          "color.rgb=clamp(color.rgb,0.0,expert_cap);\n"};
    return pl_shader_custom(shader,&trim);
}
