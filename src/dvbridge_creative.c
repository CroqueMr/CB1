/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Original CM4/resolver/fitter and replacement scalar trim kernels.
 * Historical adaptations and replacement scope: docs/GPL2-MIGRATION.md. */
#include "dvbridge_creative.h"
#include "cb1_hdr10_expert.h"
#include "cb1_dv_enhanced.h"
#include "dvbridge_metadata.h"
#include "cb1_trim_math.h"
#include <libavutil/mem.h>
#include <stdlib.h>
#include <time.h>

static uint64_t source_hash(const void *data,size_t bytes)
{
    const uint8_t *p=data;uint64_t h=UINT64_C(14695981039346656037);
    for(size_t i=0;i<bytes;i++){h^=p[i];h*=UINT64_C(1099511628211);}return h;
}
static double pq(double nits)
{
    double v=pow(nits/10000.0,2610.0/16384.0);
    return 4095*pow((3424.0/4096.0+2413.0/128.0*v)/(1+2392.0/128.0*v),2523.0/32.0);
}
static void controls(double out[5],const AVDOVIDmData *e)
{
    out[0]=e->l2.trim_slope;out[1]=e->l2.trim_offset;out[2]=e->l2.trim_power;
    out[3]=e->l2.trim_chroma_weight;out[4]=e->l2.trim_saturation_gain;
}
static void l2_detail_resolve(struct dvbridge_creative_plan *p,
    const AVDOVIDmData *lower,const AVDOVIDmData *upper)
{
    if(!lower && !upper)return;
    struct dvbridge_l2_detail *d=&p->l2_detail;
    const AVDOVIDmData *a=lower?lower:upper,*b=upper?upper:a;
    *d=(struct dvbridge_l2_detail){.level=2,.num_anchors=1,
        .codes={a->l2.ms_weight},.target_pq={a->l2.target_max_pq}};
    bool bracketed=lower && upper;
    if(bracketed && a!=b){
        d->upper_weight=cb1_trim_weight(p->target_pq,a->l2.target_max_pq,b->l2.target_max_pq);
        d->num_anchors=2;d->codes[1]=b->l2.ms_weight;d->target_pq[1]=b->l2.target_max_pq;
    }
    if(d->codes[0]==-1 && (d->num_anchors==1 || d->codes[1]==-1))
        d->state=DVBRIDGE_DETAIL_SENTINEL;
    else if(!bracketed || d->codes[0]==-1 || (d->num_anchors==2 && d->codes[1]==-1))
        d->state=DVBRIDGE_DETAIL_UNRESOLVED;
    else{
        d->state=DVBRIDGE_DETAIL_NUMERIC;d->code=d->codes[0];
        if(d->num_anchors==2)d->code+=d->upper_weight*(d->codes[1]-d->codes[0]);
    }
}
static unsigned wire_word(const uint8_t *wire)
{
    return (unsigned)wire[0]<<8 | wire[1];
}

static bool cm4_controls(const AVDOVIDmData *e,struct dvbridge_cm4_controls *out)
{
    uint8_t wire[32];
    if(dvbridge_cm4_wire(8,e->dvbridge_original_bytes,e->dvbridge_original_length,wire)<0 ||
       e->l8.target_display_index!=wire[0])return false;
    const unsigned parsed[]={e->l8.trim_slope,e->l8.trim_offset,e->l8.trim_power,
        e->l8.trim_chroma_weight,e->l8.trim_saturation_gain,e->l8.ms_weight};
    *out=(struct dvbridge_cm4_controls){.present_fields=DVBRIDGE_CM4_PRIMARY};
    for(int i=0;i<6;i++){
        out->primary[i]=wire_word(wire+1+i*2);
        if(parsed[i]!=out->primary[i])return false;
    }
    unsigned length=e->dvbridge_original_length;
    if(length>=12){
        out->present_fields|=DVBRIDGE_CM4_MID_CONTRAST;
        out->mid_contrast=wire_word(wire+13);
        if(e->l8.target_mid_contrast!=out->mid_contrast)return false;
    }
    if(length>=13){
        out->present_fields|=DVBRIDGE_CM4_CLIP_TRIM;
        out->clip_trim=wire_word(wire+15);
        if(e->l8.clip_trim!=out->clip_trim)return false;
    }
    if(length>=19){
        out->present_fields|=DVBRIDGE_CM4_SATURATION;
        memcpy(out->saturation,wire+17,6);
        if(memcmp(out->saturation,e->l8.saturation_vector_field,6))return false;
    }
    if(length>=25){
        out->present_fields|=DVBRIDGE_CM4_HUE;
        memcpy(out->hue,wire+23,6);
        if(memcmp(out->hue,e->l8.hue_vector_field,6))return false;
    }
    return true;
}

/* Public target IDs describe peak, gamut and EOTF, not a measured black level.
 * Dolby professional-support target table, 2024-02-27; see CREATIVE-MAPPING.md. */
static bool cm4_preset(unsigned index,struct dvbridge_cm4_target *out)
{
    static const struct {unsigned index,nits;enum pl_color_primaries prim;
        enum pl_color_transfer trc;} targets[]={
        {1,100,PL_COLOR_PRIM_BT_709,PL_COLOR_TRC_BT_1886},
        {16,48,PL_COLOR_PRIM_DISPLAY_P3,PL_COLOR_TRC_GAMMA26},
        {18,48,PL_COLOR_PRIM_DCI_P3,PL_COLOR_TRC_GAMMA26},
        {21,48,PL_COLOR_PRIM_DISPLAY_P3,PL_COLOR_TRC_GAMMA26},
        {27,600,PL_COLOR_PRIM_DISPLAY_P3,PL_COLOR_TRC_PQ},
        {28,600,PL_COLOR_PRIM_BT_2020,PL_COLOR_TRC_PQ},
        {37,2000,PL_COLOR_PRIM_DISPLAY_P3,PL_COLOR_TRC_PQ},
        {38,2000,PL_COLOR_PRIM_BT_2020,PL_COLOR_TRC_PQ},
        {42,108,PL_COLOR_PRIM_DISPLAY_P3,PL_COLOR_TRC_PQ},
        {48,1000,PL_COLOR_PRIM_DISPLAY_P3,PL_COLOR_TRC_PQ},
        {49,1000,PL_COLOR_PRIM_BT_2020,PL_COLOR_TRC_PQ}
    };
    for(size_t i=0;i<sizeof(targets)/sizeof(targets[0]);i++)if(index==targets[i].index){
        *out=(struct dvbridge_cm4_target){.display_index=index,.preset_nits=targets[i].nits,
            .max_pq=(uint16_t)floor(pq(targets[i].nits)+.5),
            .primaries=*pl_raw_primaries_get(targets[i].prim),
            .transfer=targets[i].trc,.origin=DVBRIDGE_CM4_PRESET};
        if(index==16)out->primaries.white=pl_raw_primaries_get(PL_COLOR_PRIM_ACES_AP0)->white;
        return true;
    }
    return false;
}

/* -2 inconsistent representation, -1 invalid target, 0 unknown, 1 resolved. */
static int cm4_custom_target(const AVDOVIDmData *e,struct dvbridge_cm4_target *out)
{
    uint8_t wire[32];struct dvbridge_cm4_target preset;
    if(dvbridge_cm4_wire(10,e->dvbridge_original_bytes,e->dvbridge_original_length,wire)<0)
        return -2;
    unsigned index=wire[0],maximum=wire_word(wire+1),minimum=wire_word(wire+3),primary=wire[5];
    if(index!=e->l10.target_display_index || maximum!=e->l10.target_max_pq ||
       minimum!=e->l10.target_min_pq || primary!=e->l10.target_primary_index)return -2;
    if(maximum<=minimum || cm4_preset(index,&preset))return -1;
    *out=(struct dvbridge_cm4_target){.display_index=index,.min_pq=minimum,.max_pq=maximum,
        .transfer=PL_COLOR_TRC_UNKNOWN,.origin=DVBRIDGE_CM4_CUSTOM,.min_pq_present=true};
    if(primary<3){
        static const enum pl_color_primaries prim[]={PL_COLOR_PRIM_DISPLAY_P3,
            PL_COLOR_PRIM_BT_709,PL_COLOR_PRIM_BT_2020};
        out->primaries=*pl_raw_primaries_get(prim[primary]);
    }else if(primary==255){
        const AVColorPrimariesDesc *parsed=&e->l10.target_display_primaries;
        const AVCIExy *xy[]={&parsed->prim.r,&parsed->prim.g,&parsed->prim.b,&parsed->wp};
        struct pl_cie_xy *dest[]={&out->primaries.red,&out->primaries.green,
            &out->primaries.blue,&out->primaries.white};
        for(int i=0;i<4;i++){
            unsigned ux=wire_word(wire+6+i*4),uy=wire_word(wire+8+i*4);
            int x=ux>=32768?(int)ux-65536:(int)ux,y=uy>=32768?(int)uy-65536:(int)uy;
            if(xy[i]->x.den<=0 || xy[i]->y.den<=0 ||
               (int64_t)xy[i]->x.num*32767!=(int64_t)x*xy[i]->x.den ||
               (int64_t)xy[i]->y.num*32767!=(int64_t)y*xy[i]->y.den)return -2;
            dest[i]->x=x/32767.0;dest[i]->y=y/32767.0;
        }
        if(!pl_primaries_valid(&out->primaries))return -1;
    }else return 0;
    return 1;
}

static bool cm4_same_gamut(const struct pl_raw_primaries *a,const struct pl_raw_primaries *b)
{
    const struct pl_cie_xy *left[]={&a->red,&a->green,&a->blue,&a->white};
    const struct pl_cie_xy *right[]={&b->red,&b->green,&b->blue,&b->white};
    for(int i=0;i<4;i++)if(lround(left[i]->x*32767)!=lround(right[i]->x*32767) ||
        lround(left[i]->y*32767)!=lround(right[i]->y*32767))return false;
    return true;
}

/* VSVDB v1/v2 report RGB on a 1/256 grid. Require the white point at
 * full metadata precision. */
static bool cm4_matches_edid_cell(const struct pl_raw_primaries *target,
                                  const struct pl_raw_primaries *reported)
{
    const struct pl_cie_xy rgb[]={target->red,target->green,target->blue};
    const struct pl_cie_xy edid[]={reported->red,reported->green,reported->blue};
    for(unsigned i=0;i<3;i++)
        if(lround(rgb[i].x*256)!=edid[i].x*256 || lround(rgb[i].y*256)!=edid[i].y*256)
            return false;
    return lround(target->white.x*32767)==lround(reported->white.x*32767) &&
           lround(target->white.y*32767)==lround(reported->white.y*32767);
}

static bool cm4_same_target(const struct dvbridge_cm4_target *a,const struct dvbridge_cm4_target *b)
{
    return a->max_pq==b->max_pq && a->min_pq==b->min_pq &&
        a->min_pq_present==b->min_pq_present && a->transfer==b->transfer &&
        cm4_same_gamut(&a->primaries,&b->primaries);
}

static bool cm4_same_controls(const struct dvbridge_cm4_controls *a,const struct dvbridge_cm4_controls *b)
{
    return a->present_fields==b->present_fields && a->mid_contrast==b->mid_contrast &&
        a->clip_trim==b->clip_trim && !memcmp(a->primary,b->primary,sizeof(a->primary)) &&
        !memcmp(a->saturation,b->saturation,sizeof(a->saturation)) &&
        !memcmp(a->hue,b->hue,sizeof(a->hue));
}

/* Different target IDs can describe the same HDR grade with distinct SDR vectors. */
static bool cm4_same_hdr_controls(const struct dvbridge_cm4_controls *a,
                                  const struct dvbridge_cm4_controls *b)
{
    return !memcmp(a->primary,b->primary,sizeof(a->primary)) &&
        ((a->present_fields&DVBRIDGE_CM4_MID_CONTRAST)?a->mid_contrast:2048)==
        ((b->present_fields&DVBRIDGE_CM4_MID_CONTRAST)?b->mid_contrast:2048) &&
        ((a->present_fields&DVBRIDGE_CM4_CLIP_TRIM)?a->clip_trim:2048)==
        ((b->present_fields&DVBRIDGE_CM4_CLIP_TRIM)?b->clip_trim:2048);
}

static const struct pl_raw_primaries *l9_primaries(unsigned index)
{
    static const enum pl_color_primaries prim[]={
        PL_COLOR_PRIM_DISPLAY_P3, PL_COLOR_PRIM_BT_709, PL_COLOR_PRIM_BT_2020,
        PL_COLOR_PRIM_BT_601_525, PL_COLOR_PRIM_BT_601_625, PL_COLOR_PRIM_DCI_P3,
        PL_COLOR_PRIM_ACES_AP0, PL_COLOR_PRIM_S_GAMUT,
    };
    /* S-Gamut3.Cine has different primaries from Sony S-Gamut. */
    static const struct pl_raw_primaries cine={
        .red={.766,.275},.green={.225,.800},.blue={.089,-.087},.white={.3127,.329},
    };
    if(index==8)return &cine;
    return index<sizeof(prim)/sizeof(prim[0])?pl_raw_primaries_get(prim[index]):NULL;
}

static double cm4_eotf(double q);

/* Opponent coordinates of the red primary relative to peak white.
 * Keep the cone cross-talk of the reconstruction, but use Ct/Cp for L8. */
static double cm4_colour_position(const struct pl_raw_primaries *prim,double peak,double *radius,double *intensity)
{
    if(!pl_primaries_valid(prim) || !(peak>0 && peak<=10000))return NAN;
    pl_matrix3x3 matrix=pl_ipt_rgb2lms(prim);
    double q[3];
    for(int i=0;i<3;i++){
        const float *row=matrix.m[i];
        double red=row[0]/((double)row[0]+row[1]+row[2]);
        if(!isfinite(red))return NAN;
        q[i]=pq(peak*fmax(0,red))/4095;
    }
    const double a=q[0]-q[1],b=q[2]-q[1];
    if(intensity)*intensity=.4*q[0]+.4*q[1]+.2*q[2];
    if(radius)*radius=hypot(6610*a+7003*b,35866*a-1086*b)/8192;
    return fabs(pq(peak)/4095-(q[0]+q[1])/2)+
        (fabs(6610*a+7003*b)+fabs(35866*a-1086*b))/8192;
}

struct colour_point {
    double x,word[2];
    unsigned rank,id;
};

/* Distinct gamuts can project to the same red. Only break exact ties. */
static bool cm4_prefer_tied_point(const struct colour_point *a,const struct colour_point *b)
{
    return a->x==b->x && (a->rank>b->rank || (a->rank==b->rank && a->id<b->id));
}

static void cm4_project_colour(struct dvbridge_creative_plan *p,
    const struct pl_raw_primaries *display,const struct dvbridge_cm4_anchor *anchors,
    const unsigned *ranks,unsigned count,const struct dvbridge_cm4_anchor *reference,
    bool display_axis)
{
    const double x=cm4_colour_position(display,p->policy.tv.peak_nits,NULL,NULL);
    if(!isfinite(x))return;
    /* Missing L9 uses the home P3 reference only for the neutral point.
     * It must not change the decoded BT.2020 container or tone curve. */
    const struct pl_raw_primaries *master=p->mastering_primaries_present?
        &p->mastering_primaries:pl_raw_primaries_get(PL_COLOR_PRIM_DISPLAY_P3);
    bool master_grade=false;
    struct colour_point lo={.x=-INFINITY},hi={.x=INFINITY};
    for(unsigned i=0;i<count+2;i++){
        struct colour_point v={.id=256};
        if(i==count+1){
            /* A nominal peak and its quantized PQ code name the same grade. */
            if(master_grade)break;
            v.x=p->cm4_output.max_pq==p->master_pq && cm4_same_gamut(display,master)?
                x:cm4_colour_position(master,cm4_eotf(p->master_pq/4095),NULL,NULL);
        }else{
            const struct dvbridge_cm4_anchor *a=i<count?&anchors[i]:reference;
            if(!a->present)continue;
            const struct dvbridge_cm4_target *t=&a->target;
            v.rank=i<count?ranks[i]:0;
            v.id=t->display_index;
            /* A grade replacing the implicit master inherits its exact
             * position. A nominal preset peak can be a fraction of a PQ
             * code away, enough to move a closely spaced neighbour. */
            const bool at_master=t->max_pq==p->master_pq && cm4_same_gamut(master,&t->primaries);
            master_grade|=at_master;
            const double nits=t->preset_nits && !at_master?t->preset_nits:cm4_eotf(t->max_pq/4095.);
            /* A unique EDID match uses the same display primaries at every
             * peak. Distinct authored gamuts still compete at full precision. */
            const struct pl_raw_primaries *basis=at_master?master:
                display_axis && i<count?display:&t->primaries;
            v.x=cm4_colour_position(basis,nits,NULL,NULL);
            if(a->controls.present_fields&DVBRIDGE_CM4_PRIMARY)
                for(int k=0;k<2;k++)v.word[k]=(int)a->controls.primary[3+k]-2048;
            /* Preserve a declared grade even if the display peak was rounded. */
            if(t->max_pq==p->cm4_output.max_pq &&
               (basis==display || cm4_same_gamut(display,basis)))
                v.x=x;
        }
        if(!isfinite(v.x))return;
        if(v.x<=x && (v.x>lo.x || cm4_prefer_tied_point(&v,&lo)))lo=v;
        if(v.x>=x && (v.x<hi.x || cm4_prefer_tied_point(&v,&hi)))hi=v;
    }
    if(!isfinite(lo.x))lo=hi;
    if(!isfinite(hi.x))hi=lo;
    double w=hi.x>lo.x?(x-lo.x)/(hi.x-lo.x):0;
    for(int k=0;k<2;k++)p->cm4_colour[k]=lo.word[k]+w*(hi.word[k]-lo.word[k]);
    p->cm4_colour_resolved=true;
}

/* An explicit neutral L9 master contributes the same endpoint as the
 * implicit master. It is not a competing edit for a quantized display. */
static bool cm4_neutral_master(const struct dvbridge_creative_plan *p,
    const struct dvbridge_cm4_anchor *a,unsigned minimum)
{
    const struct dvbridge_cm4_controls neutral={.primary={2048,2048,2048,2048,2048,2048}};
    return p->mastering_primaries_present && a->target.max_pq==p->master_pq &&
        (!a->target.min_pq_present || a->target.min_pq==minimum) &&
        cm4_same_gamut(&a->target.primaries,&p->mastering_primaries) &&
        cm4_same_hdr_controls(&a->controls,&neutral);
}

static bool cm4_targets(const AVDOVIMetadata *m,struct dvbridge_creative_plan *p,bool player_led)
{
    bool seen8[256]={0},seen10[256]={0},invalid10[256]={0},unknown=false,has_controls=false;
    struct dvbridge_cm4_anchor eligible[AV_DOVI_MAX_EXT_BLOCKS];
    unsigned ranks[AV_DOVI_MAX_EXT_BLOCKS], count=0;
    bool lower_ambiguous=false,upper_ambiguous=false,rejected_gamut=false;
    struct dvbridge_cm4_anchor reference={0};
    struct dvbridge_cm4_anchor neighbor={0};
    bool display_axis=false;
    bool ambiguous_neighbor=false;
    static const enum pl_color_primaries output_prim[]={
        [DVBRIDGE_GAMUT_BT709]=PL_COLOR_PRIM_BT_709,
        [DVBRIDGE_GAMUT_P3_D65]=PL_COLOR_PRIM_DISPLAY_P3,
        [DVBRIDGE_GAMUT_BT2020]=PL_COLOR_PRIM_BT_2020};
    p->cm4_output=(struct dvbridge_cm4_target){.max_pq=(uint16_t)floor(p->target_pq+.5),
        .primaries=*pl_raw_primaries_get(output_prim[p->policy.tv.gamut]),
        .transfer=PL_COLOR_TRC_PQ,.origin=DVBRIDGE_CM4_MANUAL};
    const struct pl_raw_primaries display=p->policy.lldv_edid_version ?
        cb1_display_primaries(&p->policy) : p->cm4_output.primaries;
    const bool player_led_bt709=p->policy.mode==DVBRIDGE_MODE_HDR10_EXPERT &&
        cm4_same_gamut(&display,pl_raw_primaries_get(PL_COLOR_PRIM_BT_709));
    const double *raw=p->policy.lldv_reported_primaries;
    const bool has_reported=p->policy.lldv_edid_version && raw[0]>0;
    const struct pl_raw_primaries reported={
        .red={raw[0],raw[1]},.green={raw[2],raw[3]},.blue={raw[4],raw[5]},.white=display.white};
    enum { FITTED_GAMUT=4, REPORTED_GAMUT=5 };
    int best_gamut=0;
    for(int i=0;i<m->num_ext_blocks;i++){
        const AVDOVIDmData *e=av_dovi_get_ext(m,i);
        if(e->level!=10)continue;
        struct dvbridge_cm4_target target;
        const unsigned id=e->l10.target_display_index;
        const int status=cm4_custom_target(e,&target);
        if(status==-2 || (!player_led && (status<0 || seen10[id])))return false;
        if(status<1)invalid10[id]=true;
        if(player_led && seen10[id] && !invalid10[id]){
            for(int j=0;j<i;j++){
                const AVDOVIDmData *prior=av_dovi_get_ext(m,j);
                if(prior->level!=10 || prior->l10.target_display_index!=id)continue;
                struct dvbridge_cm4_target earlier;
                if(cm4_custom_target(prior,&earlier)!=1 || !cm4_same_target(&target,&earlier))
                    invalid10[id]=true;
                break;
            }
        }
        seen10[id]=true;
    }
    for(int i=0;i<m->num_ext_blocks;i++){
        const AVDOVIDmData *e=av_dovi_get_ext(m,i);
        if(e->level!=8)continue;
        struct dvbridge_cm4_anchor a={.present=true};
        const unsigned id=e->l8.target_display_index;
        if(!cm4_controls(e,&a.controls))return false;
        /* Cinema trims cannot select a home grade or trigger legacy L2 fallback. */
        if(player_led && (id==16 || id==18 || id==21 || id==42))continue;
        has_controls=true;
        if(seen8[id]){
            if(!player_led)return false;
            continue;
        }
        seen8[id]=true;
        if(player_led){
            bool conflict=false;
            for(int j=i+1;j<m->num_ext_blocks;j++){
                const AVDOVIDmData *other=av_dovi_get_ext(m,j);
                if(other->level!=8 || other->l8.target_display_index!=id)continue;
                struct dvbridge_cm4_controls controls;
                if(!cm4_controls(other,&controls))return false;
                conflict|=!cm4_same_controls(&a.controls,&controls);
            }
            if(conflict){
                ambiguous_neighbor=true;
                continue;
            }
        }
        bool resolved=!(player_led && invalid10[id]) && cm4_preset(id,&a.target);
        if(!resolved && !invalid10[id])for(int j=0;j<m->num_ext_blocks;j++){
            const AVDOVIDmData *t=av_dovi_get_ext(m,j);
            if(t->level==10 && t->l10.target_display_index==e->l8.target_display_index)
                resolved=cm4_custom_target(t,&a.target)==1;
        }
        /* Older streams can define these IDs explicitly in L10. */
        if(player_led && !seen10[id] && (id==24 || id==25)){
            a.target=(struct dvbridge_cm4_target){.display_index=id,.preset_nits=300,.max_pq=lround(pq(300)),
                .primaries=*pl_raw_primaries_get(id==24?PL_COLOR_PRIM_DISPLAY_P3:PL_COLOR_PRIM_BT_2020),
                .transfer=PL_COLOR_TRC_PQ,.origin=DVBRIDGE_CM4_PRESET};
            resolved=true;
        }
        if(!resolved){unknown=true;continue;}
        /* L10 indices 0..2 use the same gamuts as L9. Equivalent signed xy
         * words must give the same projection regardless of block order. */
        if(player_led && a.target.origin==DVBRIDGE_CM4_CUSTOM){
            for(unsigned k=0;k<3;k++){
                const struct pl_raw_primaries *known=l9_primaries(k);
                if(cm4_same_gamut(&a.target.primaries,known)){
                    a.target.primaries=*known;
                    break;
                }
            }
        }
        if(player_led && id==1){
            reference=a;
            continue;
        }
        if(a.target.transfer!=PL_COLOR_TRC_UNKNOWN && a.target.transfer!=p->cm4_output.transfer)continue;
        if(player_led_bt709 && !cm4_same_gamut(&a.target.primaries,&display)){
            rejected_gamut=true;
            continue;
        }
        // A transport fit does not change the target that was declared by the display.
        int gamut=has_reported && cm4_same_gamut(&a.target.primaries,&reported)?REPORTED_GAMUT:
            cm4_same_gamut(&a.target.primaries,&display)?FITTED_GAMUT:0;
        if(!gamut && p->policy.lldv_edid_version &&
           p->policy.lldv_trim_gamut>=DVBRIDGE_GAMUT_P3_D65 &&
           p->policy.lldv_trim_gamut<=DVBRIDGE_GAMUT_BT2020 &&
           cm4_same_gamut(&a.target.primaries,
                         pl_raw_primaries_get(output_prim[p->policy.lldv_trim_gamut])))gamut=3;
        /* L10 names the target primaries and PQ bounds, not a transfer.
         * Rank resolved wide-gamut alternatives alike on both transports. */
        const bool wide_fallback=p->policy.lldv_edid_version ||
            (p->policy.mode==DVBRIDGE_MODE_HDR10_EXPERT && !player_led_bt709 &&
             (a.target.transfer==PL_COLOR_TRC_PQ ||
              (player_led && a.target.origin==DVBRIDGE_CM4_CUSTOM)));
        if(!gamut && wide_fallback){
            if(cm4_same_gamut(&a.target.primaries,pl_raw_primaries_get(PL_COLOR_PRIM_DISPLAY_P3)))gamut=2;
            else if(cm4_same_gamut(&a.target.primaries,pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020)))gamut=1;
        }
        if(!gamut){
            if(player_led && has_reported && p->policy.lldv_edid_version<=2 &&
               a.target.origin==DVBRIDGE_CM4_CUSTOM &&
               cm4_matches_edid_cell(&a.target.primaries,&reported)){
                /* Compare the full targets before collapsing aliases in the EDID cell. */
                if(neighbor.present && (!cm4_same_target(&neighbor.target,&a.target) ||
                   !cm4_same_hdr_controls(&neighbor.controls,&a.controls)))
                    ambiguous_neighbor=true;
                else if(!neighbor.present || id<neighbor.target.display_index)
                    neighbor=a;
            }
            continue;
        }
        if(player_led){
            eligible[count]=a;
            ranks[count++]=gamut;
            continue;
        }
        if(gamut<best_gamut)continue;
        if(gamut>best_gamut){
            best_gamut=gamut;
            p->cm4_output.primaries=a.target.primaries;
            p->cm4_lower=p->cm4_upper=(struct dvbridge_cm4_anchor){0};
            upper_ambiguous=lower_ambiguous=false;
        }
        if(a.target.max_pq<=p->cm4_output.max_pq){
            if(!p->cm4_lower.present || a.target.max_pq>p->cm4_lower.target.max_pq){
                p->cm4_lower=a;lower_ambiguous=false;
            }else if(a.target.max_pq==p->cm4_lower.target.max_pq)lower_ambiguous=true;
        }
        if(a.target.max_pq>=p->cm4_output.max_pq){
            if(!p->cm4_upper.present || a.target.max_pq<p->cm4_upper.target.max_pq){
                p->cm4_upper=a;upper_ambiguous=false;
            }else if(a.target.max_pq==p->cm4_upper.target.max_pq)upper_ambiguous=true;
        }
    }
    if(player_led){
        /* A quantized match can only rescue an otherwise unresolved grade.
         * It must never enter the colour axis alongside an eligible target. */
        if(neighbor.present && !ambiguous_neighbor && !unknown){
            unsigned i=0;
            while(i<count && ranks[i]<FITTED_GAMUT &&
                  cm4_neutral_master(p,&eligible[i],av_dovi_get_color(m)->source_min_pq))
                i++;
            if(i==count){
                eligible[0]=neighbor;
                ranks[0]=1;
                count=1;
                display_axis=true;
            }
        }
        for(unsigned i=0;i<count;i++){
            const struct dvbridge_cm4_anchor *a=&eligible[i];
            bool ambiguous=false,has_preset=false;
            int minimum=a->target.min_pq_present?a->target.min_pq:-1;
            for(unsigned j=0;j<count;j++){
                const struct dvbridge_cm4_anchor *b=&eligible[j];
                if(i==j || ranks[i]!=ranks[j] || a->target.max_pq!=b->target.max_pq)continue;
                /* An L10 cannot specify transfer, a preset cannot specify black.
                 * Compare all explicit minima even when a preset is present. */
                if(!cm4_same_gamut(&a->target.primaries,&b->target.primaries) ||
                   (minimum>=0 && b->target.min_pq_present && minimum!=b->target.min_pq) ||
                   !cm4_same_hdr_controls(&a->controls,&b->controls)){
                    ambiguous=true;
                    break;
                }
                if(b->target.min_pq_present)minimum=b->target.min_pq;
                has_preset|=b->target.origin==DVBRIDGE_CM4_PRESET;
            }
            /* Keep one position at the nominal peak for a matching pair. */
            if(ambiguous || (has_preset && a->target.origin==DVBRIDGE_CM4_CUSTOM)){
                eligible[i].present=false;
                continue;
            }
            if((int)ranks[i]<best_gamut)continue;
            if((int)ranks[i]>best_gamut){
                best_gamut=ranks[i];
                p->cm4_lower=p->cm4_upper=(struct dvbridge_cm4_anchor){0};
            }
            struct dvbridge_cm4_anchor *low=&p->cm4_lower,*high=&p->cm4_upper;
            if(a->target.max_pq<=p->cm4_output.max_pq &&
               (!low->present || a->target.max_pq>low->target.max_pq ||
                (a->target.max_pq==low->target.max_pq && a->target.display_index<low->target.display_index)))
                *low=*a;
            if(a->target.max_pq>=p->cm4_output.max_pq &&
               (!high->present || a->target.max_pq<high->target.max_pq ||
                (a->target.max_pq==high->target.max_pq && a->target.display_index<high->target.display_index)))
                *high=*a;
        }
        if(best_gamut==REPORTED_GAMUT){
            display_axis=true;
            for(unsigned i=0;i<count;i++)
                if(eligible[i].present && ranks[i]!=REPORTED_GAMUT &&
                   !cm4_neutral_master(p,&eligible[i],av_dovi_get_color(m)->source_min_pq)){
                    display_axis=false;
                    break;
                }
        }
        if(p->cm4_lower.present || p->cm4_upper.present)
            p->cm4_output.primaries=(p->cm4_lower.present?p->cm4_lower:p->cm4_upper).target.primaries;
    }
    /* Interpolate creative controls from the home reference. Its transfer
     * and primaries never replace the PQ display or an authored HDR grade. */
    if(reference.present && !p->cm4_lower.present &&
       (!p->cm4_upper.present || reference.target.max_pq<p->cm4_upper.target.max_pq) &&
       (p->cm4_upper.present || ((player_led || !unknown) && !rejected_gamut)))
        p->cm4_lower=reference;
    bool unknown_blocks_selection=unknown && (p->policy.mode!=DVBRIDGE_MODE_HDR10_EXPERT ||
        (!p->cm4_lower.present && !p->cm4_upper.present));
    p->cm4_targets=!has_controls?DVBRIDGE_CM4_NO_CONTROLS:unknown_blocks_selection?DVBRIDGE_CM4_UNKNOWN_TARGET:
        lower_ambiguous || upper_ambiguous || (!p->cm4_lower.present && !p->cm4_upper.present)?
        DVBRIDGE_CM4_INCOMPATIBLE_TARGETS:DVBRIDGE_CM4_TARGETS_RESOLVED;
    if(p->cm4_targets!=DVBRIDGE_CM4_TARGETS_RESOLVED){
        p->cm4_lower=p->cm4_upper=(struct dvbridge_cm4_anchor){0};
    }else if(p->cm4_lower.present && p->cm4_upper.present){
        p->cm4_weight=cb1_trim_weight(p->cm4_output.max_pq,p->cm4_lower.target.max_pq,
                                     p->cm4_upper.target.max_pq);
    }else if(player_led && p->cm4_lower.present &&
             p->master_pq>p->cm4_lower.target.max_pq){
        p->cm4_weight=cb1_trim_weight(p->cm4_output.max_pq,p->cm4_lower.target.max_pq,
                                     p->master_pq);
    }
    /* A sole home trim also has a colour axis against the neutral master. */
    if(player_led && !player_led_bt709 && p->cm4_targets==DVBRIDGE_CM4_TARGETS_RESOLVED)
        cm4_project_colour(p,has_reported?&reported:&display,eligible,ranks,count,&reference,display_axis);
    return true;
}

static double bound(double v) {return fmax(0,fmin(1,v));}
static void matrix_rgb(const double matrix[9],const double in[3],double out[3])
{
    double v[3];
    for(int i=0;i<3;i++)v[i]=matrix[i*3]*in[0]+matrix[i*3+1]*in[1]+matrix[i*3+2]*in[2];
    memcpy(out,v,sizeof(v));
}
static double cm4_eotf(double q)
{
    double v=pow(bound(q),32.0/2523);
    return 10000*pow(fmax(v-3424.0/4096,0)/(2413.0/128-2392.0/128*v),16384.0/2610);
}
/* Public IPTPQc4 matrices from pinned libplacebo colorspace.c. */
static const double cm4_ipt[9]={.4,.4,.2,4.455,-4.851,.396,.8056,.3572,-1.1628};
static const double cm4_ipt_inverse[9]={1,.0975689,.205226,1,-.113876,.133217,1,.0326151,-.676887};
static double cm4_to_ipt(const struct dvbridge_cm4_coefficients *c,const double rgb[3],double ipt[3])
{
    double lms[3];matrix_rgb(c->rgb_to_lms,rgb,lms);
    for(int i=0;i<3;i++)lms[i]=pq(fmax(0,lms[i]))/4095;
    matrix_rgb(cm4_ipt,lms,ipt);
    return fmax(lms[0],fmax(lms[1],lms[2]))-fmin(lms[0],fmin(lms[1],lms[2]));
}
static void cm4_from_ipt(const struct dvbridge_cm4_coefficients *c,const double ipt[3],double rgb[3])
{
    double lms[3];matrix_rgb(cm4_ipt_inverse,ipt,lms);
    for(int i=0;i<3;i++)lms[i]=cm4_eotf(lms[i]);
    matrix_rgb(c->lms_to_rgb,lms,rgb);
}
static bool cm4_decode(struct dvbridge_cm4_coefficients *c,const struct dvbridge_cm4_controls *raw)
{
    *c=(struct dvbridge_cm4_coefficients){.sop={1,0,1},.chroma_base=1,
        .saturation_gain=1,.mid_exponent=1};
    for(int i=0;i<6;i++)c->secondary_gain[i]=1;
    if(raw->present_fields&~31u)return false;
    if(raw->present_fields&DVBRIDGE_CM4_PRIMARY){
        for(int i=0;i<6;i++)if(raw->primary[i]>4095)return false;
        double words[5],decoded[5];for(unsigned i=0;i<5;i++)words[i]=raw->primary[i];
        cb1_trim_decode(decoded,words);memcpy(c->sop,decoded,sizeof(c->sop));
        c->chroma_base=exp2(((double)raw->primary[3]-2048)/4096);
        c->saturation_gain=exp2(((double)raw->primary[4]-2048)/4096);
        c->detail_mix=cb1_trim_detail_mix(raw->primary[5]);c->present=63;
    }
    if(raw->present_fields&DVBRIDGE_CM4_MID_CONTRAST){
        if(raw->mid_contrast>4095)return false;
        c->mid_bias=((double)raw->mid_contrast-2048)/4096;
        c->mid_exponent=exp2(2*c->mid_bias);c->present|=1u<<6;
    }
    if(raw->present_fields&DVBRIDGE_CM4_CLIP_TRIM){
        if(raw->clip_trim>4095)return false;
        c->clip_strength=.25*((double)raw->clip_trim-2048)/2048;c->present|=1u<<7;
    }
    for(int i=0;i<6;i++){
        if(raw->present_fields&DVBRIDGE_CM4_SATURATION){
            c->secondary_gain[i]=exp2(((double)raw->saturation[i]-128)/256);c->present|=1u<<8;
        }
        if(raw->present_fields&DVBRIDGE_CM4_HUE){
            c->secondary_rotation[i]=(3.14159265358979323846/12)*((double)raw->hue[i]-128)/128;
            c->present|=1u<<9;
        }
    }
    return true;
}
static bool cm4_hdr_target(const struct dvbridge_cm4_target *target,
                           const struct pl_raw_primaries *prim)
{
    return cm4_same_gamut(prim,&target->primaries) &&
        (target->transfer==PL_COLOR_TRC_UNKNOWN || target->transfer==PL_COLOR_TRC_PQ);
}

/* The trim is signed around 2048. Blend in that domain so opposite
 * adjustments cancel before converting the result to a gain. */
static double cm4_colour_trim(const struct dvbridge_cm4_anchor *a,
                              const struct dvbridge_cm4_anchor *b,unsigned field,double w)
{
    const double lo=(a->controls.present_fields&DVBRIDGE_CM4_PRIMARY)?a->controls.primary[field]:2048;
    const double hi=b->present && (b->controls.present_fields&DVBRIDGE_CM4_PRIMARY)?
        b->controls.primary[field]:2048;
    return (lo+(hi-lo)*w-2048)/4096;
}

/* Evaluate 1 - (1 - I)^3 without cancellation near black. */
static double cm4_volume(double i)
{
    return i*(3+i*(i-3));
}

bool cb1_player_led_scene_saturation(struct cb1_hdr10_expert_plan *plan,
    struct dvbridge_cm4_coefficients *c)
{
    struct dvbridge_creative_plan *p=&plan->creative;
    const unsigned peak=plan->scene.max_pq;
    const struct pl_raw_primaries *master=p->mastering_primaries_present?
        &p->mastering_primaries:pl_raw_primaries_get(PL_COLOR_PRIM_DISPLAY_P3);
    /* A black scene has no chromatic volume. Keep the requested gain finite. */
    double radius=c->saturation_radius,limit=fmax(1,c->saturation_gain);
    if(peak){
        const bool same_peak=lround(pq(c->peak_nits))==peak;
        const double nits=same_peak?c->peak_nits:cm4_eotf(peak/4095.);
        double i=0;
        cm4_colour_position(master,nits,&radius,&i);
        if(!(radius>0 && i>0))return false;
        struct pl_color_map_args args={.cb1_tone_map=&plan->tone,.cb1_cm4=plan->scene};
        memcpy(args.cb1_tone_shape,plan->tone_shape,sizeof(args.cb1_tone_shape));
        /* A shared PQ code cannot provide extra headroom through rounding
         * alone (e.g. code 3079 decodes to 1000.6 nits on a 1000-nit target). */
        const bool identity=((same_peak && plan->tone.input_max==peak/4095.f) ||
                             plan->tone.function==&pl_tone_map_clip) &&
            i>=plan->tone.output_min && i<=plan->tone.output_max &&
            !plan->shadow_offset && !plan->mid_contrast_bias &&
            !plan->tone_shape[0] && !plan->tone_shape[1] && !plan->tone_shape[2];
        const double j=identity?i:
            pl_cb1_cm4_tone_sample(&args,plan->shadow_offset,plan->mid_contrast_bias,i);
        if(!isfinite(j) || j<0)return false;
        /* The peak changes the source radius, never the display or the anchors. */
        double target=0;
        cm4_colour_position(&plan->target.hdr.prim,c->peak_nits,&target,NULL);
        if(!(target>0))return false;
        if(j>0)limit=target/radius*cm4_volume(i)/cm4_volume(j);
    }
    if(!isfinite(limit) || limit<=0)return false;
    c->saturation_radius=p->cm4_scene_radius=radius;
    c->saturation_limit=p->cm4_scene_limit=limit;
    return true;
}

bool dvbridge_creative_cm4_coefficients(struct dvbridge_cm4_coefficients *out,
    const struct dvbridge_creative_plan *p)
{
    if(!out || !p || p->status==DVBRIDGE_CREATIVE_INVALID || !p->cm4 ||
       p->cm4_targets!=DVBRIDGE_CM4_TARGETS_RESOLVED ||
       !isfinite(p->policy.tv.peak_nits) || p->policy.tv.peak_nits<=0 ||
       p->policy.tv.peak_nits>10000 || !isfinite(p->cm4_weight) ||
       p->cm4_weight<0 || p->cm4_weight>1)return false;
    const struct dvbridge_cm4_anchor *a=p->cm4_lower.present?&p->cm4_lower:&p->cm4_upper;
    const struct dvbridge_cm4_anchor *b=p->cm4_upper.present?&p->cm4_upper:a;
    if(!a->present || !b->present)return false;
    const struct pl_raw_primaries *prim=&p->cm4_output.primaries;
    const struct pl_cie_xy *xy[]={&prim->red,&prim->green,&prim->blue,&prim->white,
        &a->target.primaries.red,&a->target.primaries.green,&a->target.primaries.blue,&a->target.primaries.white,
        &b->target.primaries.red,&b->target.primaries.green,&b->target.primaries.blue,&b->target.primaries.white};
    for(int i=0;i<12;i++)if(!isfinite(xy[i]->x) || !isfinite(xy[i]->y))return false;
    if(!pl_primaries_valid(prim))return false;
    const bool reference=p->policy.mode==DVBRIDGE_MODE_HDR10_EXPERT &&
        p->cm4_lower.present && a->target.origin==DVBRIDGE_CM4_PRESET &&
        a->target.display_index==1 && a->target.transfer==PL_COLOR_TRC_BT_1886;
    if(!reference && !cm4_hdr_target(&a->target,prim))return false;
    if(b!=a && !cm4_hdr_target(&b->target,prim))return false;
    struct dvbridge_cm4_coefficients c,d;
    if(!cm4_decode(&c,&a->controls) || !cm4_decode(&d,&b->controls))return false;
    if(reference)c.detail_mix=0; /* Tone Detail is disabled for the SDR reference. */
    double w=p->cm4_weight;
    if(!p->cm4_upper.present && w>0){
        /* The untrimmed master is an endpoint, not an authored L8 block. */
        cm4_decode(&d,&(struct dvbridge_cm4_controls){0});
        d.present=c.present;
    }
#define BLEND(field) c.field+=(d.field-c.field)*w
    for(int i=0;i<3;i++)BLEND(sop[i]);
    if(p->player_led && p->cm4_colour_resolved){
        for(int i=0;i<2;i++)
            if(!(p->cm4_colour[i]>=-2048 && p->cm4_colour[i]<=2047))return false;
        c.chroma_base=exp2(p->cm4_colour[0]/4096);
        c.saturation_gain=1+p->cm4_colour[1]/4096;
    }else if(p->player_led){
        c.chroma_base=exp2(cm4_colour_trim(a,&p->cm4_upper,3,w));
        c.saturation_gain=1+cm4_colour_trim(a,&p->cm4_upper,4,w);
    }else{
        BLEND(chroma_base);BLEND(saturation_gain);
    }
    BLEND(mid_exponent);BLEND(mid_bias);BLEND(clip_strength);BLEND(detail_mix);
    for(int i=0;i<6;i++){BLEND(secondary_gain[i]);BLEND(secondary_rotation[i]);}
#undef BLEND
    c.player_led=p->player_led;
    c.one_anchor=c.present^d.present;c.present|=d.present;c.peak_nits=p->policy.tv.peak_nits;
    struct pl_raw_primaries display;
    /* L8 primaries identify the grade. In player-led mode the pixel and
     * its headroom are both in the display basis, even beyond that grade. */
    if(p->player_led){
        display=cb1_display_primaries(&p->policy);
        if(!pl_primaries_valid(&display))return false;
        prim=&display;
        if(c.saturation_gain!=1 && p->cm4_scene_radius>0){
            c.saturation_radius=p->cm4_scene_radius;
            c.saturation_limit=p->cm4_scene_limit;
        }else if(c.saturation_gain!=1){
            const struct pl_raw_primaries *master=p->mastering_primaries_present?
                &p->mastering_primaries:pl_raw_primaries_get(PL_COLOR_PRIM_DISPLAY_P3);
            const double nits=lround(pq(c.peak_nits))==p->master_pq?
                c.peak_nits:cm4_eotf(p->master_pq/4095);
            double target=0;
            cm4_colour_position(master,nits,&c.saturation_radius,NULL);
            cm4_colour_position(prim,c.peak_nits,&target,NULL);
            if(!(c.saturation_radius>0 && target>0))return false;
            c.saturation_limit=target/c.saturation_radius;
        }
    }
    pl_matrix3x3 forward=pl_ipt_rgb2lms(prim),inverse=pl_ipt_lms2rgb(prim),xyz=pl_get_rgb2xyz_matrix(prim);
    double sum=(double)xyz.m[1][0]+xyz.m[1][1]+xyz.m[1][2];
    if(!isfinite(sum) || sum<=0)return false;
    for(int i=0;i<3;i++){
        c.luma[i]=xyz.m[1][i]/sum;
        for(int j=0;j<3;j++){
            c.rgb_to_lms[i*3+j]=forward.m[i][j];c.lms_to_rgb[i*3+j]=inverse.m[i][j];
            if(!isfinite(c.rgb_to_lms[i*3+j]) || !isfinite(c.lms_to_rgb[i*3+j]))return false;
        }
    }
    if(p->policy.mode==DVBRIDGE_MODE_HDR10_EXPERT){
        /* Dolby secondary six-vector trims target SDR, not HDR10 output. */
        for(int i=0;i<6;i++){c.secondary_gain[i]=1;c.secondary_rotation[i]=0;}
    }else{
        const double vertices[6][3]={{1,0,0},{1,1,0},{0,1,0},{0,1,1},{0,0,1},{1,0,1}};
        for(int i=0;i<6;i++){
            double rgb[3],ipt[3];for(int j=0;j<3;j++)rgb[j]=vertices[i][j]*c.peak_nits/4;
            cm4_to_ipt(&c,rgb,ipt);c.hue_centres[i]=atan2(ipt[2],ipt[1]);
        }
    }
    *out=c;return true;
}
static void player_led_delta(const struct dvbridge_cm4_coefficients *c,
                             const double ipt[3],double t,double sg,double rgb[3])
{
    if(t!=0 || sg!=1){
        const double change=(sg-1)+sg*3*t;
        /* Add only the change in LMS. A rounded inverse at zero weight
         * would introduce a visible code step on a dark channel at the peak. */
        double lms[3],delta[3];
        matrix_rgb(c->rgb_to_lms,rgb,lms);
        matrix_rgb(cm4_ipt_inverse,(double[]){4*t*ipt[0],change*ipt[1],change*ipt[2]},delta);
        for(int i=0;i<3;i++)
            delta[i]=cm4_eotf(pq(fmax(0,lms[i]))/4095+delta[i])-lms[i];
        matrix_rgb(c->lms_to_rgb,delta,delta);
        for(int i=0;i<3;i++)rgb[i]+=delta[i];
    }
}

/* L8 Chroma Weight acts on the chromatic radius. The signed trim
 * changes intensity and chroma together, independently of Saturation Gain. */
static void player_led_chroma(const struct dvbridge_cm4_coefficients *c,
                              const double ipt[3],double radius,double span,double rgb[3])
{
    /* On a ray S/I = constant, d[I(1+4uS)]/dI vanishes at uS=-1/8.
     * Beyond that point stronger negative trims would reverse the ramp. */
    double t=fmax(-1./8,log2(c->chroma_base)*radius);
    /* Compare the trimmed and neutral envelopes at the same source radius.
     * The common gamut compression has already been applied to the pixel. */
    double sg=c->saturation_gain;
    if(sg!=1){
        const double x=fmin(1,radius/c->saturation_radius),w=x*x*x;
        const double limit=c->saturation_limit;
        sg=((1-w)*sg+w*fmin(sg,limit))/((1-w)+w*fmin(1,limit));
    }
    if(t>0){
        /* Join the linear response tangentially to the remaining PQ headroom.
         * A zero secondary channel must not cancel the whole trim. */
        double hi=fmax(rgb[0],fmax(rgb[1],rgb[2]));
        double base[3]={rgb[0],rgb[1],rgb[2]};
        if(sg!=1){
            player_led_delta(c,ipt,0,sg,base);
            hi=fmax(hi,fmax(base[0],fmax(base[1],base[2])));
        }
        const double top=pq(fmax(0,hi))/4095;
        const double gap=pq(c->peak_nits)/4095-top;
        const double room=gap/(4*top);
        if(gap<=0)t=0;
        else if(hi>0 && t>room/2){
            /* Probe the end of the ray independently of the requested weight.
             * Keep the conservative shoulder when a weak channel would vanish. */
            double edge[3]={rgb[0],rgb[1],rgb[2]},k=1;
            player_led_delta(c,ipt,room,sg,edge);
            /* Bound the slope of the blend when the probe grazes zero. */
            double travel=0;
            for(int i=0;i<3;i++)travel+=fabs(base[i]-edge[i]);
            double width=fmax(hi/8192,sqrt((hi/8192)*(travel/3)));
            for(int i=0;i<3;i++)
                k=fmin(k,bound(fmin(base[i],edge[i])/fmax(base[i],width)));
            const double safe=room*(1-room/(4*t));
            /* I grows by 4t, opponents by 3t. Reserve the differential
             * over the cone span and join the two slopes continuously. */
            const double m=gap/(4*top+span);
            const double joint=t<=.75*m?t:m*(1-m/(16*t-8*m));
            /* A rising weak channel must not subtract headroom. */
            t=safe+k*k*(3-2*k)*fmax(0,joint-safe);
        }
    }
    const double input[3]={rgb[0],rgb[1],rgb[2]};
    player_led_delta(c,ipt,t,sg,rgb);
    if(rgb[0]<0 || rgb[1]<0 || rgb[2]<0){
        /* An IPT ray can leave and re-enter the RGB volume. Move toward
         * the input chromaticity at the requested intensity gain instead.
         * Regularize grazing intersections at the geometric mean of the
         * displacement and the shader's cancellation threshold. */
        const double neutral=t==0?0:cm4_eotf(ipt[0]*(1+4*t));
        const double scale=t==0?1:neutral/fmax(cm4_eotf(ipt[0]),1e-30);
        double delta[3],distance=0,mag=0,fraction=0;
        for(int i=0;i<3;i++){
            double base=fmax(0,input[i])*scale;
            /* Keep negative CW's contraction on the anchor too. Otherwise
             * a grazing component can restore the original saturation. */
            if(t<0)base+=(-3*t)*(neutral-base);
            delta[i]=base-rgb[i];
            mag=fmax(mag,fmax(base,fabs(rgb[i])));
            distance+=fabs(delta[i]);
        }
        const double floor_delta=sqrt((mag/8192)*(distance/3));
        for(int i=0;i<3;i++)
            if(rgb[i]<0)fraction=fmax(fraction,-rgb[i]/fmax(delta[i],floor_delta));
        for(int i=0;i<3;i++)rgb[i]=fmax(0,rgb[i]+fraction*delta[i]);
    }
    /* When an increase hits the peak, release the linked reductions
     * toward the untrimmed colour. A neutral anchor can bleach yellow. */
    const double high=fmax(rgb[0],fmax(rgb[1],rgb[2]));
    if(high>c->peak_nits){
        double delta[3],travel=0,fraction=0;
        for(int i=0;i<3;i++){
            delta[i]=fmin(c->peak_nits,fmax(0,input[i]))-rgb[i];
            travel+=fabs(delta[i]);
        }
        const double width=sqrt((high/8192)*(travel/3));
        for(int i=0;i<3;i++)
            if(rgb[i]>c->peak_nits)
                fraction=fmax(fraction,(rgb[i]-c->peak_nits)/fmax(-delta[i],width));
        for(int i=0;i<3;i++)
            rgb[i]=fmin(c->peak_nits,rgb[i]+fraction*fmax(0,delta[i]));
    }
}

bool dvbridge_creative_cm4_apply_source(const struct dvbridge_cm4_coefficients *c,
    const double source[3],const double input[3],double out[3])
{
    if(c->player_led && c->saturation_gain!=1 &&
       !(c->saturation_radius>0 && c->saturation_limit>0))return false;
    double rgb[3],y=0,peak=c->peak_nits;bool gray;
    for(int i=0;i<3;i++){
        if(!isfinite(input[i]))return false;
        rgb[i]=c->sop[0]==1 && c->sop[1]==0 && c->sop[2]==1?input[i]:
            peak*pow(bound(input[i]/peak*c->sop[0]+c->sop[1]),c->sop[2]);
        y+=rgb[i]*c->luma[i];
    }
    gray=rgb[0]==rgb[1] && rgb[1]==rgb[2];
    if(gray)y=rgb[0];
    if(y>0 && c->mid_exponent!=1){
        double x=bound(y/peak),a=pow(x,c->mid_exponent),b=pow(1-x,c->mid_exponent),mapped=peak*a/(a+b);
        for(int i=0;i<3;i++)rgb[i]=gray?mapped:rgb[i]*mapped/y;
    }
    y=0;for(int i=0;i<3;i++)y+=rgb[i]*c->luma[i];if(gray)y=rgb[0];
    if(y>0 && c->clip_strength!=0){
        double x=bound(y/peak),t=bound((x-.5)/.5),mapped=peak*bound(x+c->clip_strength*x*t*t*(3-2*t));
        for(int i=0;i<3;i++)rgb[i]=gray?mapped:rgb[i]*mapped/y;
    }
    bool secondary=false;
    for(int i=0;i<6;i++)secondary|=c->secondary_gain[i]!=1 || c->secondary_rotation[i]!=0;
    const bool colour=secondary || c->chroma_base!=1 || c->saturation_gain!=1;
    if(colour && fmax(fmax(rgb[0],rgb[1]),rgb[2])-fmin(fmin(rgb[0],rgb[1]),rgb[2])>1e-12){
        double ipt[3];const double span=cm4_to_ipt(c,rgb,ipt);
        const double radius=hypot(ipt[1],ipt[2]);
        if(radius>=1e-7 && c->player_led && (c->chroma_base!=1 || !secondary)){
            pl_matrix3x3 m=pl_ipt_rgb2lms(pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020));
            double q[3];
            for(int i=0;i<3;i++){
                double v=0;
                for(int j=0;j<3;j++)v+=m.m[i][j]*source[j];
                if(!isfinite(v))return false;
                q[i]=pq(fmax(0,v))/4095;
            }
            double a=q[0]-q[1],b=q[2]-q[1];
            double s=source[0]==source[1] && source[1]==source[2]?0:
                hypot(6610*a+7003*b,35866*a-1086*b)/8192;
            player_led_chroma(c,ipt,s,span,rgb);
        }else if(radius>=1e-7){
            double z=bound(ipt[0]/(pq(peak)/4095));
            double gain=c->saturation_gain*pow(c->chroma_base,2*z-1);
            ipt[1]*=gain;ipt[2]*=gain;
            double hue=atan2(ipt[2],ipt[1]),weights[6],sum=0,log_gain=0,turn=0;
            for(int i=0;i<6;i++){weights[i]=exp(4*(cos(hue-c->hue_centres[i])-1));sum+=weights[i];}
            for(int i=0;i<6;i++){log_gain+=weights[i]/sum*log(c->secondary_gain[i]);turn+=weights[i]/sum*c->secondary_rotation[i];}
            double ct=ipt[1],cp=ipt[2];gain=exp(log_gain);
            ipt[1]=gain*(cos(turn)*ct-sin(turn)*cp);ipt[2]=gain*(sin(turn)*ct+cos(turn)*cp);
            cm4_from_ipt(c,ipt,rgb);
        }
    }
    for(int i=0;i<3;i++)if(!isfinite(rgb[i]))return false;
    memcpy(out,rgb,sizeof(rgb));return true;
}

bool dvbridge_creative_cm4_apply(const struct dvbridge_cm4_coefficients *c,const double input[3],double out[3])
{
    return dvbridge_creative_cm4_apply_source(c,input,input,out);
}
bool dvbridge_creative_cm4_trim_rgb(const struct dvbridge_creative_plan *p,const double input[3],double out[3])
{
    struct dvbridge_cm4_coefficients c;
    return input && out && dvbridge_creative_cm4_coefficients(&c,p) && dvbridge_creative_cm4_apply(&c,input,out);
}
struct trim_fit {
    struct dvbridge_cm4_coefficients c;
    struct dvbridge_creative_plan l2;
    unsigned source[5];
    double influence, anchor_peak, source_peak, baseline_error;
    bool cm4;
    double gray_input[257], gray_source[257], gray_goal[257];
    double colour_input[24][3], colour_goal[24][3], colour_rgb_goal[24][3];
};

static double enhanced_nits(double value,double source_peak,double target_peak)
{
    double x=bound(value/source_peak),gate=bound(value);
    gate=gate*gate*(3-2*gate);
    double highlight=bound((x-.25)/.75);highlight=highlight*highlight*(3-2*highlight);
    double mapped=value*(1+fmax(0,target_peak/source_peak-1)*highlight*gate);
    x=bound(value/fmin(source_peak,target_peak));
    return mapped*(1+.15*gate*4*x*(1-x));
}

static bool control_response(const struct trim_fit *f,const double words[5],
                         const double input[3],double out[3])
{
    if(!f->cm4){
        struct dvbridge_creative_plan p=f->l2;
        for(int i=0;i<5;i++)p.codes[i]+=f->influence*(words[i]-f->source[i]);
        return dvbridge_creative_trim_rgb(&p,input,out);
    }
    struct dvbridge_cm4_coefficients c=f->c;
    for(int i=0;i<3;i++)c.sop[i]+=f->influence*(words[i]-f->source[i])/4096;
    c.chroma_base+=f->influence*(exp2((words[3]-2048)/4096)-exp2(((double)f->source[3]-2048)/4096));
    c.saturation_gain+=f->influence*(exp2((words[4]-2048)/4096)-exp2(((double)f->source[4]-2048)/4096));
    return dvbridge_creative_cm4_apply(&c,input,out);
}

static bool fit_response(const struct trim_fit *f,const unsigned words[5],
                         const double input[3],double out[3])
{
    double decoded[5];for(int i=0;i<5;i++)decoded[i]=words[i];
    return control_response(f,decoded,input,out);
}

static bool fit_samples(struct trim_fit *f,double source_peak)
{
    f->source_peak=source_peak;
    /* Inputs are already content-mapped, not reconstructed source pixels. */
    double q=pq(fmin(source_peak,f->c.peak_nits))/4095;
    for(int i=0;i<257;i++){
        double in=cm4_eotf(q*i/256),rgb[3];f->gray_input[i]=in;
        if(!fit_response(f,f->source,(double[3]){in,in,in},rgb))return false;
        f->gray_source[i]=pq(fmax(0,rgb[0]))/4095;
        double goal=enhanced_nits(rgb[0],source_peak,f->c.peak_nits);
        if(rgb[0]>0)goal=fmin(goal,fmax(rgb[0],f->c.peak_nits));
        f->gray_goal[i]=pq(fmax(0,goal))/4095;
    }
    static const double vertices[6][3]={{1,0,0},{1,1,0},{0,1,0},{0,1,1},{0,0,1},{1,0,1}};
    for(int i=0;i<(f->cm4?24:18);i++){
        double value=cm4_eotf(q*(.1+.4*(i%3))),rgb[3],goal[3],y=0;
        if(i<18)for(int j=0;j<3;j++)f->colour_input[i][j]=value*vertices[i/3][j];
        else{
            /* Mixed near-black colours expose errors hidden by gamut vertices. */
            static const unsigned channels[6][3]={{0,1,2},{0,2,1},{1,0,2},{1,2,0},{2,0,1},{2,1,0}};
            double peak=fmin(source_peak,f->c.peak_nits);
            const double low[3]={fmin(10,peak*.01),fmin(1,peak*.001),0};
            for(int j=0;j<3;j++)f->colour_input[i][j]=low[channels[i-18][j]];
        }
        if(!fit_response(f,f->source,f->colour_input[i],rgb))return false;
        for(int j=0;j<3;j++)y+=rgb[j]*f->c.luma[j];
        double mapped=enhanced_nits(y,source_peak,f->c.peak_nits);
        double maximum=fmax(fmax(rgb[0],rgb[1]),rgb[2]);
        if(maximum>0)mapped=fmin(mapped,y*fmax(1,f->c.peak_nits/maximum));
        for(int j=0;j<3;j++)goal[j]=y>0?rgb[j]*mapped/y:rgb[j];
        cm4_to_ipt(&f->c,goal,f->colour_goal[i]);
        memcpy(f->colour_rgb_goal[i],goal,sizeof(goal));
    }
    return true;
}

static bool validate_words(const struct trim_fit *f,const unsigned words[5],
                           struct dvbridge_creative_edit_report *report)
{
    report->candidate_evaluations++;
    double last=0;
    for(int i=0;i<257;i++){
        double in=f->gray_input[i],rgb[3];
        if(!fit_response(f,words,(double[3]){in,in,in},rgb))return false;
        double q=pq(fmax(0,rgb[0]))/4095;
        if(i==0){
            bool source_lift=f->gray_source[0]>pq(0)/4095+1e-12;
            if(source_lift!=(q>pq(0)/4095+1e-12))return false;
            if(fabs(q-f->gray_source[0])>2e-5)return false;
        }else{
            if(q<last-1e-12)return false;
            if(fabs(f->gray_source[i]-f->gray_source[i-1])<=1e-12 && fabs(q-last)>2e-5)return false;
            if(f->gray_source[i]-f->gray_source[i-1]>2e-5 && q-last<=1e-12)return false;
        }
        if(in<=1 && fabs(q-f->gray_source[i])>2.0/1024)return false;
        if(q<f->gray_source[i]-2e-5)return false;
        last=q;double err=fabs(q-f->gray_goal[i]);
        report->maximum_pq_error=fmax(report->maximum_pq_error,err);
        /* Exact gray remains achromatic; matrix residuals are not creative chroma. */
        if(fmax(fmax(rgb[0],rgb[1]),rgb[2])-fmin(fmin(rgb[0],rgb[1]),rgb[2])>1e-12){
            double ipt[3];cm4_to_ipt(&f->c,rgb,ipt);
            if(hypot(ipt[1],ipt[2])>1e-7)return false;
        }
    }
    for(int i=0;i<(f->cm4?24:18);i++){
        double rgb[3],ipt[3];if(!fit_response(f,words,f->colour_input[i],rgb))return false;
        if(i>=18)for(int j=0;j<3;j++)report->maximum_pq_error=fmax(report->maximum_pq_error,
            fabs(pq(fmax(0,rgb[j]))/4095-pq(fmax(0,f->colour_rgb_goal[i][j]))/4095));
        cm4_to_ipt(&f->c,rgb,ipt);
        report->maximum_pq_error=fmax(report->maximum_pq_error,fabs(ipt[0]-f->colour_goal[i][0]));
        double a=hypot(ipt[1],ipt[2]),b=hypot(f->colour_goal[i][1],f->colour_goal[i][2]);
        if(b<=1e-7){if(a>1e-7)return false;continue;}
        report->maximum_relative_chroma_error=fmax(report->maximum_relative_chroma_error,fabs(a-b)/b);
        double angle=fabs(remainder(atan2(ipt[2],ipt[1])-atan2(f->colour_goal[i][2],f->colour_goal[i][1]),2*3.14159265358979323846));
        report->maximum_hue_error=fmax(report->maximum_hue_error,angle*180/3.14159265358979323846);
    }
    return true;
}

static double fit_error(const struct trim_fit *f,const unsigned words[5])
{
    double error=0,last=0;
    /* Search and validation use the same shadow and clipping constraints. */
    for(int i=0;i<257;i++){
        double in=f->gray_input[i],rgb[3];
        if(!fit_response(f,words,(double[3]){in,in,in},rgb))return INFINITY;
        double q=pq(fmax(0,rgb[0]))/4095,d=(q-f->gray_goal[i])*1024/2;
        if((i==0 && (fabs(q-f->gray_source[i])>2e-5 ||
            (f->gray_source[0]>pq(0)/4095+1e-12)!=(q>pq(0)/4095+1e-12))) ||
           (in<=1 && fabs(q-f->gray_source[i])>2.0/1024) ||
           (q<f->gray_source[i]-2e-5) ||
           (i && (q<last-1e-12 ||
            (fabs(f->gray_source[i]-f->gray_source[i-1])<=1e-12 && fabs(q-last)>2e-5) ||
            (f->gray_source[i]-f->gray_source[i-1]>2e-5 && q-last<=1e-12))))return INFINITY;
        last=q;
        error=fmax(error,d*d);
    }
    for(int i=0;i<(f->cm4?24:18);i++){
        double rgb[3],ipt[3];if(!fit_response(f,words,f->colour_input[i],rgb))return INFINITY;
        if(i>=18)for(int j=0;j<3;j++){
            double d=(pq(fmax(0,rgb[j]))-pq(fmax(0,f->colour_rgb_goal[i][j])))/4095*1024/2;
            error=fmax(error,d*d);
        }
        cm4_to_ipt(&f->c,rgb,ipt);
        double chroma=hypot(f->colour_goal[i][1],f->colour_goal[i][2]);
        for(int j=0;j<3;j++){
            double scale=j?fmax(1e-7,chroma)*.02:2.0/1024;
            double d=(ipt[j]-f->colour_goal[i][j])/scale;error=fmax(error,d*d);
        }
    }
    return error;
}

static bool accept_fit(const struct trim_fit *f,const unsigned words[5],double error,
                       unsigned evaluations,struct dvbridge_creative_edit_report *report)
{
    /* Require an actual reduction towards the objective, not just edited words. */
    if(!(error<=1 && (f->baseline_error<=1e-18 ||
        (error<=f->baseline_error*.8 && memcmp(words,f->source,sizeof(f->source))))))return false;
    struct dvbridge_creative_edit_report accepted=*report;
    if(!validate_words(f,words,&accepted) || accepted.maximum_pq_error>2.0/1024 ||
       accepted.maximum_relative_chroma_error>.02 || accepted.maximum_hue_error>.5)return false;
    accepted.candidate_evaluations+=evaluations;*report=accepted;return true;
}

static bool fit_words(struct trim_fit *f,unsigned words[5],struct dvbridge_creative_edit_report *report)
{
    memcpy(words,f->source,sizeof(f->source));
    double best=fit_error(f,words);f->baseline_error=best;unsigned evaluations=1;
    report->reference_error_before=fmax(report->reference_error_before,sqrt(best));
    /* Stop only after full validation of an identity or a modified solution. */
    if(accept_fit(f,words,best,evaluations,report)){
        report->reference_error_after=fmax(report->reference_error_after,sqrt(best));return true;
    }
    /* Bounded search over existing controls, evaluated in the resolved domain. */
    for(unsigned pass=0;pass<2;pass++)for(unsigned step=256;step;step/=2){
        for(int j=0;j<5;j++){
            unsigned selected=words[j],trial[5];
            for(int direction=-1;direction<=1;direction+=2){
                int value=(int)words[j]+direction*(int)step;
                if(value<0 || value>4095 || abs(value-(int)f->source[j])>512)continue;
                memcpy(trial,words,sizeof(trial));trial[j]=value;
                double error=fit_error(f,trial);evaluations++;
                if(error<best){best=error;selected=value;}
            }
            words[j]=selected;
        }
        if(accept_fit(f,words,best,evaluations,report)){
            report->reference_error_after=fmax(report->reference_error_after,sqrt(best));return true;
        }
    }
    report->candidate_evaluations+=evaluations;
    report->reference_error_after=fmax(report->reference_error_after,sqrt(best));
    return false;
}

static void write_l8_words(AVDOVIDmData *e,const unsigned words[5])
{
    e->l8.trim_slope=words[0];e->l8.trim_offset=words[1];e->l8.trim_power=words[2];
    e->l8.trim_chroma_weight=words[3];e->l8.trim_saturation_gain=words[4];
    for(int i=0;i<5;i++)for(unsigned bit=0;bit<12;bit++){
        unsigned pos=8+12*i+bit;uint8_t mask=1u<<(7-pos%8);
        e->dvbridge_original_bytes[pos/8]=(e->dvbridge_original_bytes[pos/8]&~mask) |
            (((words[i]>>(11-bit))&1)?mask:0);
    }
}

static bool fit_anchor(struct trim_fit *f,const struct dvbridge_creative_plan *p,
                       const AVDOVIMetadata *m,const AVDOVIDmData *e)
{
    struct dvbridge_creative_plan basis=*p;struct dvbridge_cm4_anchor a={.present=true};
    f->cm4=e->level==8;
    if(f->cm4){
        if(!cm4_controls(e,&a.controls))return false;
        bool resolved=cm4_preset(e->l8.target_display_index,&a.target);
        if(!resolved)for(int i=0;i<m->num_ext_blocks;i++){
            const AVDOVIDmData *t=av_dovi_get_ext(m,i);
            if(t->level==10 && t->l10.target_display_index==e->l8.target_display_index)
                resolved=cm4_custom_target(t,&a.target)==1;
        }
        /* L10 resolves absolute bounds/gamut, not a display EOTF. */
        if(!resolved)return false;
        for(int i=0;i<5;i++)f->source[i]=a.controls.primary[i];
        f->anchor_peak=cm4_eotf(a.target.max_pq/4095.0);
        /* Known SDR/different-gamut anchors remain intact and have no HDR influence. */
        if((a.target.transfer!=PL_COLOR_TRC_PQ && a.target.transfer!=PL_COLOR_TRC_UNKNOWN) ||
           !dvbridge_creative_cm4_coefficients(&f->c,p))return true;
        bool lower=p->cm4_lower.present && p->cm4_lower.target.display_index==a.target.display_index;
        bool upper=p->cm4_upper.present && p->cm4_upper.target.display_index==a.target.display_index;
        f->influence=lower && upper?1:lower?(p->cm4_upper.present?1-p->cm4_weight:1):
            upper?(p->cm4_lower.present?p->cm4_weight:1):0;
        return true;
    }else{
        a.target=(struct dvbridge_cm4_target){.max_pq=e->l2.target_max_pq,
            .primaries=*pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020),.transfer=PL_COLOR_TRC_PQ};
        a.controls.present_fields=DVBRIDGE_CM4_PRIMARY;
        for(int i=0;i<6;i++)a.controls.primary[i]=2048;
        double raw[5];controls(raw,e);for(int i=0;i<5;i++)f->source[i]=raw[i];
        f->anchor_peak=cm4_eotf(a.target.max_pq/4095.0);
        const AVDOVIDmData *lower=NULL,*upper=NULL;
        for(int i=0;i<m->num_ext_blocks;i++){
            const AVDOVIDmData *t=av_dovi_get_ext(m,i);if(t->level!=2)continue;
            if(t->l2.target_max_pq<=p->target_pq && (!lower || t->l2.target_max_pq>lower->l2.target_max_pq))lower=t;
            if(t->l2.target_max_pq>=p->target_pq && (!upper || t->l2.target_max_pq<upper->l2.target_max_pq))upper=t;
        }
        if(!lower)lower=upper;
        double q1=lower?lower->l2.target_max_pq:0,q2=upper?upper->l2.target_max_pq:p->master_pq;
        double w=cb1_trim_weight(p->target_pq,q1,q2);
        f->influence=(lower==e?1-w:0)+(upper==e?w:0);
    }
    basis.cm4=true;basis.cm4_targets=DVBRIDGE_CM4_TARGETS_RESOLVED;basis.cm4_output=a.target;
    basis.cm4_lower=a;basis.cm4_upper=(struct dvbridge_cm4_anchor){0};basis.cm4_weight=0;
    /* Coefficients provide the target colour basis; L2 uses the resolved codes. */
    f->l2=*p;
    return dvbridge_creative_cm4_coefficients(&f->c,&basis);
}

static enum dvbridge_creative_status resolve_creative(struct dvbridge_creative_plan *out,
    const void *metadata,size_t bytes,const struct dvbridge_policy *policy,bool display_curve,bool disable_l2)
{
    if(!out)return DVBRIDGE_CREATIVE_INVALID;
    *out=(struct dvbridge_creative_plan){.status=DVBRIDGE_CREATIVE_INVALID};
    if(!metadata || (uintptr_t)metadata%_Alignof(AVDOVIMetadata) ||
       !dvbridge_metadata_bounds(metadata,bytes) ||
       dvbridge_policy_validate(policy)!=DVBRIDGE_POLICY_VALID ||
       (policy->mode!=DVBRIDGE_MODE_HDR10_EXPERT && policy->mode!=DVBRIDGE_MODE_ENHANCED_DV))
        return out->status;
    struct dvbridge_creative_plan p={.policy=*policy,.source_bytes=bytes,
        .source_hash=source_hash(metadata,bytes),.target_pq=pq(policy->tv.peak_nits)};
    const AVDOVIMetadata *m=metadata;const AVDOVIColorMetadata *c=av_dovi_get_color(m);
    if(c->source_min_pq>=c->source_max_pq || c->source_max_pq>4095)return out->status;
    p.master_pq=c->source_max_pq;
    const AVDOVIDmLevel1 *l1=NULL;
    const AVDOVIDmData *l3=NULL,*l9=NULL,*lower=NULL,*upper=NULL;
    bool l3_conflict=false;
    unsigned versions=0;
    bool authored_cm4=false;
    const bool player_led=display_curve && policy->mode==DVBRIDGE_MODE_HDR10_EXPERT;
    p.player_led=player_led;
    const int target_code=player_led ? lround(p.target_pq) : -1;
    const AVDOVIDmData *exact=NULL;
    double low[5],high[5];bool spatial=false;
    for(int i=0;i<5;i++)p.codes[i]=2048;
    for(int i=0;i<m->num_ext_blocks;i++){
        const AVDOVIDmData *e=av_dovi_get_ext(m,i);
        if(e->level<32)p.preserved_levels|=1u<<e->level;
        if(e->level==1 && !player_led){if(l1)return out->status;l1=&e->l1;}
        if(e->level==3){
            if(l3){
                if(!player_led)return out->status;
                l3_conflict|=memcmp(&l3->l3,&e->l3,sizeof(e->l3))!=0;
            }else l3=e;
        }
        if(e->level==9){
            if(l9 && (!player_led || l9->dvbridge_original_length!=e->dvbridge_original_length ||
               memcmp(l9->dvbridge_original_bytes,e->dvbridge_original_bytes,sizeof(e->dvbridge_original_bytes)) ||
               l9->l9.source_primary_index!=e->l9.source_primary_index ||
               memcmp(&l9->l9.source_display_primaries,&e->l9.source_display_primaries,
                      sizeof(e->l9.source_display_primaries))))return out->status;
            l9=e;
        }
        if(e->level==3 || (e->level>=8 && e->level<=11) || e->level==254)p.cm4=true;
        if(e->level==3 || (e->level>=8 && e->level<=11) || e->level==254){
            uint8_t wire[32];
            if(e->dvbridge_raw_magic!=0x41424456 ||
               dvbridge_cm4_wire(e->level,e->dvbridge_original_bytes,e->dvbridge_original_length,wire)<0)
                return out->status;
            if(e->level==3){
                unsigned values[3]={e->l3.min_pq_offset,e->l3.max_pq_offset,e->l3.avg_pq_offset};
                for(int j=0;j<3;j++)if(values[j]!=((unsigned)wire[j*2]<<8|wire[j*2+1]))return out->status;
            }else if(e->level==254){
                /* Auto 2 adds a carrier block without a decoded source version. */
                versions++;
                authored_cm4=wire[0]==0 && e->l254.dm_mode==0 &&
                    (wire[1]==2 || wire[1]==3) && e->l254.dm_version_index==wire[1];
            }
        }
        if(e->level!=2 || (player_led && disable_l2))continue;
        double codes[5];controls(codes,e);
        bool unusable=!e->l2.target_max_pq || e->l2.target_max_pq>4095 ||
            e->l2.ms_weight < -1 || e->l2.ms_weight>4095;
        for(int j=0;j<5;j++)unusable|=codes[j]>4095;
        if(unusable){
            if(player_led)continue;
            return out->status;
        }
        bool duplicate=false;
        for(int j=0;j<(player_led?m->num_ext_blocks:i);j++){
            if(j==i)continue;
            const AVDOVIDmData *other=av_dovi_get_ext(m,j);
            if(other->level!=2 || other->l2.target_max_pq!=e->l2.target_max_pq)continue;
            if(!player_led)return out->status;
            if(j<i || memcmp(&e->l2,&other->l2,sizeof(e->l2)))duplicate=true;
        }
        if(duplicate)continue;
        spatial|=e->l2.ms_weight!=-1;
        if(e->l2.target_max_pq==target_code)exact=e;
        if(e->l2.target_max_pq<=p.target_pq && (!lower || e->l2.target_max_pq>lower->l2.target_max_pq))lower=e;
        if(e->l2.target_max_pq>=p.target_pq && (!upper || e->l2.target_max_pq<upper->l2.target_max_pq))upper=e;
    }
    if(player_led)l1=dvbridge_scene_l1(m);
    if(l3_conflict)l3=NULL;
    if(l9){
        unsigned index=l9->dvbridge_original_bytes[0];
        if(index!=l9->l9.source_primary_index)return out->status;
        const struct pl_raw_primaries *known=l9_primaries(index);
        if(known && (index<3 || policy->mode==DVBRIDGE_MODE_HDR10_EXPERT)){
            p.mastering_primaries=*known;
            p.mastering_primaries_present=true;
        }else if(index==255){
            const AVColorPrimariesDesc *parsed=&l9->l9.source_display_primaries;
            const AVCIExy *source[]={&parsed->prim.r,&parsed->prim.g,&parsed->prim.b,&parsed->wp};
            struct pl_cie_xy *xy[]={&p.mastering_primaries.red,&p.mastering_primaries.green,
                &p.mastering_primaries.blue,&p.mastering_primaries.white};
            for(int i=0;i<4;i++){
                const uint8_t *raw=l9->dvbridge_original_bytes+1+i*4;
                unsigned x=(unsigned)raw[0]<<8|raw[1],y=(unsigned)raw[2]<<8|raw[3];
                int sx=x>=32768?(int)x-65536:(int)x,sy=y>=32768?(int)y-65536:(int)y;
                if(policy->mode==DVBRIDGE_MODE_HDR10_EXPERT &&
                   (source[i]->x.den<=0 || source[i]->y.den<=0 ||
                    (int64_t)source[i]->x.num*32767!=(int64_t)sx*source[i]->x.den ||
                    (int64_t)source[i]->y.num*32767!=(int64_t)sy*source[i]->y.den)){
                    out->reason=DVBRIDGE_CREATIVE_MASTERING_INCONSISTENT;return out->status;
                }
                xy[i]->x=(x>=32768?(int)x-65536:(int)x)/32767.0;
                xy[i]->y=(y>=32768?(int)y-65536:(int)y)/32767.0;
            }
            if(!pl_primaries_valid(&p.mastering_primaries))return out->status;
            /* Compare all eight signed L9 words after validation. Tiny coordinate
             * rounding differences otherwise select a different gamut mapping. */
            if(policy->mode==DVBRIDGE_MODE_HDR10_EXPERT){
                for(unsigned i=0;(known=l9_primaries(i));i++){
                    if(cm4_same_gamut(&p.mastering_primaries,known)){
                        p.mastering_primaries=*known;
                        break;
                    }
                }
            }
            p.mastering_primaries_present=true;
        }else if(policy->mode==DVBRIDGE_MODE_HDR10_EXPERT){
            p.status=DVBRIDGE_CREATIVE_UNSUPPORTED;
            p.reason=DVBRIDGE_CREATIVE_MASTERING_UNSUPPORTED;
            *out=p;return p.status;
        }
    }
    if(p.cm4 && !cm4_targets(m,&p,player_led))return out->status;
    const bool typed_cm4=player_led && versions==1 && authored_cm4;
    const bool implicit_cm4=player_led && !versions && l3;
    const bool cm4_analysis_only=typed_cm4 && l3 && p.cm4_targets==DVBRIDGE_CM4_NO_CONTROLS;
    if(l1){
        double effective[3]={l1->min_pq,l1->max_pq,l1->avg_pq};
        /* L3 is signed normalized PQ; L1 uses full-range 12-bit PQ. */
        if(l3){effective[0]+=((int)l3->l3.min_pq_offset-2048)*(4095.0/2048.0);
            effective[1]+=((int)l3->l3.max_pq_offset-2048)*(4095.0/2048.0);
            effective[2]+=((int)l3->l3.avg_pq_offset-2048)*(4095.0/2048.0);}
        if(display_curve && effective[0]<0)effective[0]=0;
        /* A maximum that rounds to black is still a representable endpoint. */
        if((typed_cm4 || implicit_cm4) && effective[1]<0 && effective[1]>-.5)effective[1]=0;
        if(player_led && l3 && effective[1]>4095)effective[1]=4095;
        const double curve_mean=effective[2]/4095.0;
        /* An extreme midtone offset can cross either valid scene bound.
         * Keep independently authored endpoints on the player-led curve. */
        if(player_led && l3 && effective[0]<=effective[1])
            effective[2]=fmax(effective[0],fmin(effective[1],effective[2]));
        bool invalid=effective[0]<0 || effective[0]>effective[2] || effective[2]>effective[1] || effective[1]>4095;
        if(policy->mode==DVBRIDGE_MODE_HDR10_EXPERT)
            invalid|=l1->min_pq>l1->avg_pq || l1->avg_pq>l1->max_pq || l1->max_pq>4095;
        if(invalid){
            if(policy->mode!=DVBRIDGE_MODE_HDR10_EXPERT)return out->status;
            /* Unusable scene statistics do not invalidate reconstruction or trims. */
            for(int j=0;j<3;j++)effective[j]=0;
        }
        for(int j=0;j<3;j++)p.analysis[j]=(uint16_t)floor(effective[j]+.5);
        if(player_led && !invalid)p.curve_mean_pq=bound(curve_mean);
        p.analysis_valid=!invalid;
        p.authored_cm4_analysis=typed_cm4 || (implicit_cm4 && !invalid);
        p.l1_present=policy->mode!=DVBRIDGE_MODE_HDR10_EXPERT || p.analysis[1]>0;
        p.l3_present=l3!=NULL;
    }
    /* A CM4 scene can have analysis without any authored L8 target. Its
     * legacy trims must not replace that analysis or apply it twice. */
    if(cm4_analysis_only && p.l3_present && p.analysis_valid)
        exact=lower=upper=NULL;
    if(policy->mode==DVBRIDGE_MODE_HDR10_EXPERT){
        l2_detail_resolve(&p,exact ? exact : lower,exact ? exact : upper);
        spatial=p.l2_detail.state==DVBRIDGE_DETAIL_NUMERIC ||
            p.l2_detail.state==DVBRIDGE_DETAIL_UNRESOLVED;
    }
    p.anchor_present=lower || upper;
    if(lower || upper){
        if(!lower)lower=upper;
        controls(low,lower);
        double q1=lower->l2.target_max_pq,q2;
        if(upper){controls(high,upper);q2=upper->l2.target_max_pq;}
        else {
            // An authored endpoint at or above the master leaves no neutral segment.
            for(int j=0;j<5;j++)high[j]=player_led && p.master_pq<=q1 ? low[j] : 2048;
            q2=p.master_pq;
        }
        cb1_trim_blend(p.codes,low,high,5,cb1_trim_weight(p.target_pq,q1,q2));
    }
    p.backend=p.anchor_present?(p.cm4?DVBRIDGE_CREATIVE_CM29_COMPATIBILITY:DVBRIDGE_CREATIVE_CM29):DVBRIDGE_CREATIVE_NONE;
    p.reason=!p.anchor_present?DVBRIDGE_CREATIVE_NO_ANCHOR:p.cm4?DVBRIDGE_CREATIVE_CM4_RENDER_PARTIAL:
        spatial?DVBRIDGE_CREATIVE_SPATIAL_UNQUALIFIED:DVBRIDGE_CREATIVE_OK;
    if(policy->mode==DVBRIDGE_MODE_HDR10_EXPERT && !p.l1_present)
        p.reason=l1?DVBRIDGE_CREATIVE_STATIC_UNUSABLE_L1:DVBRIDGE_CREATIVE_STATIC_MISSING_L1;
    p.status=p.anchor_present?DVBRIDGE_CREATIVE_READY:DVBRIDGE_CREATIVE_NEUTRAL;
    if(policy->mode==DVBRIDGE_MODE_ENHANCED_DV && p.cm4){
        p.backend=DVBRIDGE_CREATIVE_PRESERVE_CM4;p.reason=DVBRIDGE_CREATIVE_CM4_EDIT_UNQUALIFIED;
        p.status=DVBRIDGE_CREATIVE_UNSUPPORTED;
    }else if(p.anchor_present)p.applied_levels|=1u<<2;
    if(policy->mode==DVBRIDGE_MODE_HDR10_EXPERT){
        if(p.l1_present)p.applied_levels|=1u<<1;
        if(p.l3_present && p.l1_present)p.applied_levels|=1u<<3;
        if(p.mastering_primaries_present)p.applied_levels|=1u<<9;
    }
    p.l2_coverage.present=p.anchor_present?
        (policy->mode==DVBRIDGE_MODE_HDR10_EXPERT?63u:31u):0;
    if(p.applied_levels&(1u<<2))p.l2_coverage.applied=p.l2_coverage.present&31u;
    p.l2_coverage.preserved=p.l2_coverage.present&~p.l2_coverage.applied;
    struct dvbridge_cm4_coefficients decoded;
    if(dvbridge_creative_cm4_coefficients(&decoded,&p)){
        p.l8_coverage.present=p.l8_coverage.preserved=decoded.present;
        p.l8_coverage.one_anchor=decoded.one_anchor;
    }
    *out=p;return p.status;
}

enum dvbridge_creative_status dvbridge_creative_resolve(struct dvbridge_creative_plan *out,
    const void *metadata,size_t bytes,const struct dvbridge_policy *policy)
{
    return resolve_creative(out,metadata,bytes,policy,false,false);
}

enum dvbridge_creative_status dvbridge_creative_resolve_display_curve(struct dvbridge_creative_plan *out,
    const void *metadata,size_t bytes,const struct dvbridge_policy *policy,bool disable_l2)
{
    return resolve_creative(out,metadata,bytes,policy,true,disable_l2);
}

double dvbridge_creative_scene_weight(const struct dvbridge_creative_plan *p)
{
    if(!p->l1_present)return 1;
    if(!p->analysis[1])return 0;
    double t=bound((cm4_eotf(p->analysis[2]/4095.0)/cm4_eotf(p->analysis[1]/4095.0)-.1)/.4);
    return 1-.5*t*t*(3-2*t);
}

static bool enhanced_source_from_plan(struct cb1_dv_enhanced_source *out,
    const AVDOVIMetadata *m,const struct dvbridge_creative_plan *p,enum dvbridge_gamut target_gamut)
{
    *out=(struct cb1_dv_enhanced_source){.master=cm4_eotf(p->master_pq/4095),.l1_present=p->l1_present};
    memcpy(out->analysis,p->analysis,sizeof(out->analysis));
    struct dvbridge_cm4_anchor lower={0},upper={0};
    enum pl_color_primaries gamut=target_gamut==DVBRIDGE_GAMUT_BT709?PL_COLOR_PRIM_BT_709:
        target_gamut==DVBRIDGE_GAMUT_P3_D65?PL_COLOR_PRIM_DISPLAY_P3:PL_COLOR_PRIM_BT_2020;
    /* Resolve L8 independently: an unknown extra does not erase usable anchors. */
    for(int family=8;family>=2;family-=6){
        for(int i=0;i<m->num_ext_blocks;i++){
            const AVDOVIDmData *e=av_dovi_get_ext(m,i);
            if(e->level!=family)continue;
            struct dvbridge_cm4_anchor a={.present=true};
            if(family==8){
                if(!cm4_controls(e,&a.controls))return false;
                bool resolved=cm4_preset(e->l8.target_display_index,&a.target);
                if(!resolved)for(int j=0;j<m->num_ext_blocks;j++){
                    const AVDOVIDmData *t=av_dovi_get_ext(m,j);
                    if(t->level==10 && t->l10.target_display_index==e->l8.target_display_index)
                        resolved=cm4_custom_target(t,&a.target)==1;
                }
                if(!resolved)continue;
            }else{
                a.target=(struct dvbridge_cm4_target){.max_pq=e->l2.target_max_pq,
                    .primaries=*pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020),.transfer=PL_COLOR_TRC_PQ};
                a.controls.present_fields=DVBRIDGE_CM4_PRIMARY;
                double raw[5];controls(raw,e);
                for(unsigned j=0;j<5;j++)a.controls.primary[j]=raw[j];
                a.controls.primary[5]=2048;
            }
            struct dvbridge_cm4_coefficients check;
            if(!cm4_decode(&check,&a.controls))return false;
            /* L2 has no authored gamut; only explicit L8 targets can mismatch. */
            if((a.target.transfer!=PL_COLOR_TRC_UNKNOWN && a.target.transfer!=PL_COLOR_TRC_PQ) ||
               cm4_eotf(a.target.max_pq/4095.0)<=100 ||
               (family==8 && !cm4_same_gamut(&a.target.primaries,pl_raw_primaries_get(gamut))))continue;
            if(a.target.max_pq<=p->target_pq){
                if(lower.present && a.target.max_pq==lower.target.max_pq)return false;
                if(!lower.present || a.target.max_pq>lower.target.max_pq)lower=a;
            }
            if(a.target.max_pq>=p->target_pq){
                if(upper.present && a.target.max_pq==upper.target.max_pq)return false;
                if(!upper.present || a.target.max_pq<upper.target.max_pq)upper=a;
            }
        }
        if(!lower.present && !upper.present)continue;
        out->family=family;
        out->anchors[0]=lower.present?lower:upper;out->count=1;out->weights[0]=1;
        if(lower.present && upper.present && lower.target.max_pq!=upper.target.max_pq){
            out->count=2;out->anchors[1]=upper;
            out->weights[1]=bound((p->target_pq-lower.target.max_pq)/(upper.target.max_pq-lower.target.max_pq));
            out->weights[0]=1-out->weights[1];
        }
        break;
    }
    return true;
}

static bool prepare_enhanced(struct dvbridge_creative_plan *plan,struct cb1_dv_enhanced_source *out,
    const void *metadata,size_t bytes,const struct dvbridge_policy *policy,bool guided)
{
    if(!out)return false;
    *out=(struct cb1_dv_enhanced_source){0};
    if(!policy || policy->mode!=DVBRIDGE_MODE_ENHANCED_DV ||
       dvbridge_creative_resolve(plan,metadata,bytes,policy)==DVBRIDGE_CREATIVE_INVALID ||
       !enhanced_source_from_plan(out,metadata,plan,policy->tv.gamut))return false;
    if(!guided || out->family==8 || !(plan->preserved_levels&(1u<<8)))return true;
    /* Resolve a trim in its declared gamut; do not reinterpret its coefficients. */
    const enum dvbridge_gamut gamuts[]={DVBRIDGE_GAMUT_P3_D65,DVBRIDGE_GAMUT_BT2020,DVBRIDGE_GAMUT_BT709};
    for(unsigned i=0;i<3;i++){
        if(gamuts[i]==policy->tv.gamut)continue;
        struct cb1_dv_enhanced_source candidate;
        if(!enhanced_source_from_plan(&candidate,metadata,plan,gamuts[i]))return false;
        if(candidate.family==8){*out=candidate;break;}
    }
    return true;
}

bool dvbridge_creative_enhanced_source(struct cb1_dv_enhanced_source *out,
    const void *metadata,size_t bytes,const struct dvbridge_policy *policy)
{
    struct dvbridge_creative_plan plan;
    return prepare_enhanced(&plan,out,metadata,bytes,policy,false);
}

bool dvbridge_creative_enhanced_source_b(struct cb1_dv_enhanced_source *out,
    const void *metadata,size_t bytes,const struct dvbridge_policy *policy)
{
    struct dvbridge_creative_plan plan;
    return prepare_enhanced(&plan,out,metadata,bytes,policy,true);
}

bool dvbridge_creative_prepare_enhanced(struct dvbridge_creative_plan *plan,struct cb1_dv_enhanced_source *out,
    const void *metadata,size_t bytes,const struct dvbridge_policy *policy)
{
    return prepare_enhanced(plan,out,metadata,bytes,policy,policy && policy->adaptive!=DVBRIDGE_ADAPTIVE_A);
}

enum dvbridge_creative_status dvbridge_creative_edit(void **output,size_t *output_bytes,
    const void *metadata,size_t bytes,const struct dvbridge_creative_plan *p,
    struct dvbridge_creative_edit_report *report)
{
    struct dvbridge_creative_edit_report local={.status=DVBRIDGE_CREATIVE_INVALID};
    if(!report)report=&local;*report=local;
    if(!output || !output_bytes)return DVBRIDGE_CREATIVE_INVALID;
    *output=NULL;*output_bytes=0;
    if(!p || p->status==DVBRIDGE_CREATIVE_INVALID || p->policy.mode!=DVBRIDGE_MODE_ENHANCED_DV ||
       !metadata || (uintptr_t)metadata%_Alignof(AVDOVIMetadata) ||
       !dvbridge_metadata_bounds(metadata,bytes) || bytes!=p->source_bytes ||
       source_hash(metadata,bytes)!=p->source_hash ||
       dvbridge_policy_validate(&p->policy)!=DVBRIDGE_POLICY_VALID)return DVBRIDGE_CREATIVE_INVALID;
    AVDOVIMetadata *m=av_memdup(metadata,bytes);if(!m)return DVBRIDGE_CREATIVE_INVALID;
    struct timespec start,end;bool timed=clock_gettime(CLOCK_MONOTONIC,&start)==0;
    bool changed=false,rejected=false,unresolved=false;
    double source_peak=cm4_eotf(p->master_pq/4095);
    double scene=dvbridge_creative_scene_weight(p);
    int selected[2]={-1,-1};double influence[2]={0,0},anchor_peak[2]={0,0};
    bool present[2]={false,false};
    /* Resolve every family before mutation; compatibility cannot hide an unknown L8. */
    for(int i=0;i<m->num_ext_blocks;i++){
        AVDOVIDmData *e=av_dovi_get_ext(m,i);if(e->level!=2 && e->level!=8)continue;
        unsigned family=e->level==8;present[family]=true;
        struct trim_fit f={0};
        struct dvbridge_creative_coverage *coverage=e->level==8?&report->l8_coverage:&report->l2_coverage;
        if(e->level==8){
            struct dvbridge_cm4_controls raw;struct dvbridge_cm4_coefficients decoded;
            if(!cm4_controls(e,&raw) || !cm4_decode(&decoded,&raw)){av_free(m);return report->status;}
            coverage->present|=decoded.present;
        }else coverage->present|=31;
        if(!fit_anchor(&f,p,m,e)){unresolved=true;continue;}
        if(f.influence>0 && (f.influence>influence[family] ||
           (f.influence==influence[family] && f.anchor_peak>anchor_peak[family]))){
            selected[family]=i;influence[family]=f.influence;anchor_peak[family]=f.anchor_peak;
        }
    }
    bool identity=scene==0;
    if(!unresolved && !identity)for(unsigned family=0;family<2;family++){
        if(!present[family])continue;
        int i=selected[family];
        if(i<0){rejected=true;break;}
        AVDOVIDmData *e=av_dovi_get_ext(m,i);if(e->level!=2 && e->level!=8)continue;
        struct trim_fit f={0};unsigned words[5];
        if(!fit_anchor(&f,p,m,e) || !fit_samples(&f,source_peak) || !fit_words(&f,words,report)){
            rejected=true;break;
        }
        struct dvbridge_creative_coverage *coverage=e->level==8?&report->l8_coverage:&report->l2_coverage;
        for(int j=0;j<5;j++)if(words[j]!=f.source[j]){changed=true;coverage->edited|=1u<<j;}
        if(e->level==8){
            write_l8_words(e,words);struct dvbridge_cm4_controls check;
            if(!cm4_controls(e,&check)){av_free(m);return report->status;}
        }else{
            e->l2.trim_slope=words[0];e->l2.trim_offset=words[1];e->l2.trim_power=words[2];
            e->l2.trim_chroma_weight=words[3];e->l2.trim_saturation_gain=words[4];
        }
    }
    if(rejected || unresolved){
        memcpy(m,metadata,bytes);report->l2_coverage.edited=report->l8_coverage.edited=0;
        report->status=DVBRIDGE_CREATIVE_UNSUPPORTED;
        report->reason=unresolved?DVBRIDGE_CREATIVE_EDIT_TARGET_UNRESOLVED:DVBRIDGE_CREATIVE_EDIT_NOT_REPRESENTABLE;
    }else{
        report->status=changed?DVBRIDGE_CREATIVE_READY:DVBRIDGE_CREATIVE_NEUTRAL;
        if(!present[0] && !present[1])report->reason=DVBRIDGE_CREATIVE_NO_ANCHOR;
    }
    report->l2_coverage.preserved=report->l2_coverage.present&~report->l2_coverage.edited;
    report->l8_coverage.preserved=report->l8_coverage.present&~report->l8_coverage.edited;
    report->l8_coverage.one_anchor=p->l8_coverage.one_anchor;
    if(timed && clock_gettime(CLOCK_MONOTONIC,&end)==0)
        report->fit_ns=(uint64_t)(end.tv_sec-start.tv_sec)*1000000000+end.tv_nsec-start.tv_nsec;
    *output=m;*output_bytes=bytes;
    return report->status;
}

bool dvbridge_creative_trim_rgb(const struct dvbridge_creative_plan *p,const double input[3],double out[3])
{
    if(!p || !input || !out || p->status==DVBRIDGE_CREATIVE_INVALID || p->policy.tv.peak_nits<=0)return false;
    return cb1_trim_rgb(out,input,p->policy.tv.peak_nits,p->codes);
}

bool dvbridge_hdr10plus_trims_neutral(const void *metadata,size_t bytes)
{
    const AVDOVIMetadata *m=metadata;
    if(!dvbridge_metadata_bounds(m,bytes))return false;
    for(int i=0;i<m->num_ext_blocks;i++){
        const AVDOVIDmData *e=av_dovi_get_ext(m,i);
        if(e->level==2){
            const AVDOVIDmLevel2 *v=&e->l2;
            if(v->trim_slope!=2048 || v->trim_offset!=2048 || v->trim_power!=2048 ||
               v->trim_chroma_weight!=2048 || v->trim_saturation_gain!=2048 || v->ms_weight!=-1)return false;
        }else if(e->level==8){
            struct dvbridge_cm4_controls c;
            if(!cm4_controls(e,&c))return false;
            for(int j=0;j<6;j++){
                if(c.primary[j]!=2048 || ((c.present_fields&DVBRIDGE_CM4_SATURATION) && c.saturation[j]!=128) ||
                   ((c.present_fields&DVBRIDGE_CM4_HUE) && c.hue[j]!=128))return false;
            }
            if(((c.present_fields&DVBRIDGE_CM4_MID_CONTRAST) && c.mid_contrast!=2048) ||
               ((c.present_fields&DVBRIDGE_CM4_CLIP_TRIM) && c.clip_trim!=2048))return false;
        }
    }
    return true;
}
