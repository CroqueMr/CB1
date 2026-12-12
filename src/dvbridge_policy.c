/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "dvbridge_policy.h"
#include <math.h>

bool dvbridge_sdr_target(const struct dvbridge_sdr_profile *p,double *peak,double *gamma,double *black)
{
    if(!p || !peak || !gamma || !black || p->preset<DVBRIDGE_SDR_REFERENCE ||
       p->preset>DVBRIDGE_SDR_CUSTOM ||
       (p->gamut!=DVBRIDGE_GAMUT_UNSET && p->gamut!=DVBRIDGE_GAMUT_BT709 &&
        p->gamut!=DVBRIDGE_GAMUT_BT2020))return false;
    double n=p->preset==DVBRIDGE_SDR_REFERENCE?100:p->preset==DVBRIDGE_SDR_BRIGHT?200:p->peak_nits;
    double g=p->preset==DVBRIDGE_SDR_REFERENCE?2.4:p->preset==DVBRIDGE_SDR_BRIGHT?2.2:p->gamma;
    double b=p->preset==DVBRIDGE_SDR_CUSTOM?p->black_nits:0;
    if(!isfinite(n) || n<20 || n>500 || !isfinite(g) || g<1.8 || g>2.8 ||
       !isfinite(b) || b<0 || b>5 || b>=n)return false;
    *peak=n;*gamma=g;*black=b;return true;
}

bool dvbridge_curve_controls_validate(const struct dvbridge_curve_config *c)
{
    const bool identity = c && c->hdr_mapping.mode == PL_CB1_BASE_IDENTITY;
    if (!c || !pl_cb1_processing_controls_valid(&c->processing) || !isfinite(c->target_nits) || !isfinite(c->sdr_white_nits) ||
        c->sdr_white_nits <= 0 || c->sdr_white_nits > 10000 ||
        c->target_nits < (c->output_hdr10 ? 50 : 20) ||
        c->target_nits > (c->output_hdr10 ? 10000 : 500) ||
        !isfinite(c->sdr_gamma) || (c->sdr_gamma && (c->sdr_gamma < 1.8f || c->sdr_gamma > 2.8f)) ||
        !isfinite(c->black_nits) || c->black_nits < 0 || c->black_nits > 5 ||
        c->gamut < DVBRIDGE_GAMUT_UNSET || c->gamut > DVBRIDGE_GAMUT_BT2020 ||
        (!c->output_hdr10 && c->gamut == DVBRIDGE_GAMUT_P3_D65) ||
        !isfinite(c->processing_target_nits) || c->processing_target_nits < 0 ||
        c->processing_target_nits > c->target_nits ||
        (pl_cb1_processing_quick_active(&c->processing) &&
         ((!identity && c->processing.quick.domain_nits != c->target_nits) || c->num_points ||
          pl_cb1_processing_value(&c->processing,PL_CB1_TWEAK_MAPPING))) ||
        (c->conversion_preset && (c->source_hdr == c->output_hdr10 || c->num_points ||
          pl_cb1_processing_value(&c->processing, PL_CB1_TWEAK_MAPPING))) ||
        !pl_cb1_hdr_mapping_valid(c->hdr_mapping) ||
        (c->hdr_mapping.target_peak &&
         (c->hdr_mapping.target_peak > c->target_nits ||
          (c->hdr_mapping.mode == PL_CB1_BASE_HDR &&
           c->conversion_preset != (c->source_hdr != c->output_hdr10)) ||
          (c->hdr_mapping.mode == PL_CB1_BASE_HDR && c->conversion_preset &&
           (!c->source_hdr || !c->hdr_mapping.compressor.ratio)) ||
          (c->hdr_mapping.mode == PL_CB1_BASE_IDENTITY &&
           (!c->conversion_preset || c->source_hdr == c->output_hdr10 ||
            (c->processing.quick.domain_nits && c->processing.quick.domain_nits < c->target_nits))) ||
          ((c->hdr_mapping.mode == PL_CB1_BASE_SDR_EXPANSION ||
            pl_cb1_standard_sdr_expansion(c->hdr_mapping.mode)) &&
           (!c->conversion_preset || c->source_hdr || !c->output_hdr10)) ||
          (pl_cb1_dynamic_mapping(c->hdr_mapping.mode) &&
           ((!c->source_hdr && c->output_hdr10) ||
            c->conversion_preset != (c->source_hdr != c->output_hdr10))) ||
          ((c->hdr_mapping.mode == PL_CB1_BASE_BT2446A ||
            c->hdr_mapping.mode == PL_CB1_BASE_SDR_REFERENCE) &&
           (!c->conversion_preset || !c->source_hdr || c->output_hdr10)) ||
          c->compressor.ratio || c->num_points ||
          pl_cb1_processing_value(&c->processing, PL_CB1_TWEAK_MAPPING))) ||
        !pl_cb1_compressor_valid(c->compressor) ||
        (c->compressor.ratio && (!c->conversion_preset || !c->source_hdr || c->output_hdr10)) ||
        c->num_points == 1 || c->num_points > DVBRIDGE_CURVE_MAX_POINTS)
        return false;
    if (!c->num_points)
        return true;
    const float source_peak = c->source_hdr ? 10000 : 100;
    if (c->points[0].source_nits != 0 || c->points[0].output_nits != 0 ||
        c->points[c->num_points-1].source_nits != source_peak)
        return false;
    for (unsigned i = 1; i < c->num_points; i++) {
        const struct dvbridge_curve_point *p = &c->points[i];
        if (!isfinite(p->source_nits) || !isfinite(p->output_nits) ||
            p->source_nits <= p[-1].source_nits || p->output_nits < p[-1].output_nits ||
            p->output_nits > c->target_nits)
            return false;
    }
    return true;
}

bool dvbridge_curve_validate(const struct dvbridge_curve_config *c)
{
    return dvbridge_curve_controls_validate(c) && pl_cb1_processing_valid(&c->processing);
}

enum dvbridge_policy_status dvbridge_policy_validate(const struct dvbridge_policy *policy)
{
    if (!policy || policy->mode < DVBRIDGE_MODE_DISABLED ||
        policy->mode >= DVBRIDGE_MODE_COUNT)
        return DVBRIDGE_POLICY_INVALID_VALUE;
    if(policy->mode==DVBRIDGE_MODE_SDR){
        double peak,gamma,black;
        return policy->adaptive==DVBRIDGE_ADAPTIVE_A &&
            dvbridge_sdr_target(&policy->sdr,&peak,&gamma,&black)?
            DVBRIDGE_POLICY_VALID:DVBRIDGE_POLICY_INVALID_VALUE;
    }
    if(policy->adaptive<DVBRIDGE_ADAPTIVE_A || policy->adaptive>DVBRIDGE_ADAPTIVE_B_FP16 ||
       (policy->adaptive!=DVBRIDGE_ADAPTIVE_A && policy->mode!=DVBRIDGE_MODE_ENHANCED_DV))
        return DVBRIDGE_POLICY_INVALID_VALUE;
    const struct dvbridge_tv_profile *tv = &policy->tv;
    if(policy->lldv_edid_version){
        if(policy->lldv_edid_version>2 || (policy->mode!=DVBRIDGE_MODE_PLAYER_LED &&
            policy->mode!=DVBRIDGE_MODE_HDR10_EXPERT))return DVBRIDGE_POLICY_INVALID_VALUE;
        const double *xy=policy->lldv_primaries;
        for(unsigned i=0;i<6;i+=2){
            unsigned j=(i+2)%6;
            if(!isfinite(xy[i]) || !isfinite(xy[i+1]) || xy[i]<=0 || xy[i+1]<=0 ||
               xy[i]+xy[i+1]>1.000001 ||
               (xy[j]-xy[i])*(.3290-xy[i+1])-(xy[j+1]-xy[i+1])*(.3127-xy[i])<=.000001)
                return DVBRIDGE_POLICY_INVALID_VALUE;
        }
    }
    if (tv->panel < DVBRIDGE_PANEL_UNSET || tv->panel > DVBRIDGE_PANEL_LCD ||
        tv->gamut < DVBRIDGE_GAMUT_UNSET || tv->gamut > DVBRIDGE_GAMUT_BT2020 ||
        !isfinite(tv->peak_nits) || tv->peak_nits < 0 || tv->peak_nits > 10000)
        return DVBRIDGE_POLICY_INVALID_VALUE;
    const bool calibrated = policy->mode == DVBRIDGE_MODE_HDR10_EXPERT ||
                            policy->mode == DVBRIDGE_MODE_PLAYER_LED;
    if (tv->peak_nits == 0 && tv->panel == DVBRIDGE_PANEL_UNSET &&
        tv->gamut == DVBRIDGE_GAMUT_UNSET)
        return (calibrated || policy->mode == DVBRIDGE_MODE_ENHANCED_DV) ?
            DVBRIDGE_POLICY_TV_PROFILE_REQUIRED : DVBRIDGE_POLICY_VALID;
    if (tv->gamut == DVBRIDGE_GAMUT_UNSET)
        return DVBRIDGE_POLICY_TV_PROFILE_REQUIRED;
    /* The maximum Dolby v2 black code is PQ 620, approximately 1.029 nits. */
    const double max_black = policy->lldv_edid_version==2 ? 1.029 :
                             policy->lldv_edid_version==1 ? 1 : .5;
    if(calibrated &&
       (tv->peak_nits<50 || !isfinite(policy->expert_black_nits) ||
        policy->expert_black_nits<0 || policy->expert_black_nits>max_black ||
        policy->expert_black_nits>=tv->peak_nits ||
        (policy->expert_output_bits && (policy->expert_output_bits<10 || policy->expert_output_bits>16))))
        return DVBRIDGE_POLICY_INVALID_VALUE;
    return tv->peak_nits > 0 ? DVBRIDGE_POLICY_VALID : DVBRIDGE_POLICY_INVALID_VALUE;
}

bool dvbridge_identity_equal(const struct dvbridge_identity *a, const struct dvbridge_identity *b)
{
    return a && b && a->stream == b->stream && a->picture == b->picture &&
           a->revision == b->revision;
}
