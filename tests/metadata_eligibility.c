/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "dvbridge_core.h"
#include "dvbridge_placebo.h"
#include "task3_fixture.h"
#include <stdio.h>
#include <string.h>

static void adaptive_black_l1(void)
{
    size_t bytes;
    AVDOVIMetadata *m = task3_fixture(&bytes);
    struct dvbridge_policy p = {.revision=1, .mode=DVBRIDGE_MODE_ENHANCED_DV,
        .adaptive=DVBRIDGE_ADAPTIVE_B_FP16,
        .tv={2300,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_P3_D65}};
    struct dvbridge_color color;
    struct pl_color_space target;
    struct dvbridge_hdr10_metadata signal;
    m->num_ext_blocks=1;
    AVDOVIDmData *l1=av_dovi_get_ext(m,0);
    *l1=(AVDOVIDmData){.level=1};
    assert(dvbridge_reference_map(&color,&target,&signal,&p,m,bytes,false));
    assert(color.color.hdr.max_pq_y==0 && color.color.hdr.avg_pq_y==0);
    av_dovi_get_header(m)->disable_residual_flag=0;
    AVDOVIDataMapping *mapping=av_dovi_get_mapping(m);
    mapping->nlq_method_idc=AV_DOVI_NLQ_LINEAR_DZ;
    for(unsigned j=0;j<3;j++) { mapping->nlq[j].nlq_offset=512; mapping->nlq[j].linear_deadzone_slope=1; }
    assert(!dvbridge_reference_map(&color,&target,&signal,&p,m,bytes,false));
    assert(dvbridge_reference_map(&color,&target,&signal,&p,m,bytes,true));
    assert(color.dovi.nlq_active);
    l1->l1.avg_pq=1;
    assert(!dvbridge_reference_map(&color,&target,&signal,&p,m,bytes,true));
    l1->l1.avg_pq=0; l1->l1.min_pq=1;
    assert(!dvbridge_reference_map(&color,&target,&signal,&p,m,bytes,true));
    l1->l1.min_pq=0; l1->l1.max_pq=4096;
    assert(!dvbridge_reference_map(&color,&target,&signal,&p,m,bytes,true));
    l1->l1.max_pq=0;
    m->num_ext_blocks=2; *av_dovi_get_ext(m,1)=*l1;
    assert(!dvbridge_reference_map(&color,&target,&signal,&p,m,bytes,true));
    m->num_ext_blocks=0;
    assert(!dvbridge_reference_map(&color,&target,&signal,&p,m,bytes,true));
    av_free(m);
}

static void adaptive_unknown_mastering(void)
{
    size_t bytes;
    AVDOVIMetadata *m = task3_fixture(&bytes);
    struct dvbridge_policy p = {.revision=1, .mode=DVBRIDGE_MODE_ENHANCED_DV,
        .adaptive=DVBRIDGE_ADAPTIVE_B_FP16,
        .tv={2300,DVBRIDGE_PANEL_OLED,DVBRIDGE_GAMUT_P3_D65}};
    struct dvbridge_color color, absent;
    struct pl_color_space target;
    struct dvbridge_hdr10_metadata signal;
    m->num_ext_blocks=1;
    *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=1,.l1={.min_pq=0,.avg_pq=1000,.max_pq=3000}};
    assert(dvbridge_reference_map(&absent,&target,&signal,&p,m,bytes,false));
    m->num_ext_blocks=2;
    AVDOVIDmData *l6=av_dovi_get_ext(m,1);
    /* Missing static mastering range must not reject an independently valid RPU. */
    *l6=(AVDOVIDmData){.level=6,.l6={.max_cll=1000,.max_fall=400}};
    void *original=av_memdup(m,bytes);assert(original);
    assert(dvbridge_reference_map(&color,&target,&signal,&p,m,bytes,false));
    assert(color.color.hdr.min_luma==absent.color.hdr.min_luma);
    assert(color.color.hdr.max_luma==absent.color.hdr.max_luma);
    assert(!memcmp(original,m,bytes));
    av_free(original);
    l6->l6.max_luminance=1000;l6->l6.min_luminance=50;
    assert(dvbridge_reference_map(&color,&target,&signal,&p,m,bytes,false));
    assert(color.color.hdr.max_luma==1000 && color.color.hdr.min_luma>0);
    l6->l6.max_luminance=0;
    assert(!dvbridge_reference_map(&color,&target,&signal,&p,m,bytes,false));
    l6->l6.max_luminance=10001;
    assert(!dvbridge_reference_map(&color,&target,&signal,&p,m,bytes,false));
    l6->l6.min_luminance=0;l6->l6.max_luminance=0;
    m->num_ext_blocks=3;*av_dovi_get_ext(m,2)=*l6;
    assert(!dvbridge_reference_map(&color,&target,&signal,&p,m,bytes,false));
    av_free(m);
}

int main(void)
{
    adaptive_black_l1();
    adaptive_unknown_mastering();
    size_t bytes;
    AVDOVIMetadata *m = task3_fixture(&bytes);
    void *original = av_memdup(m, bytes);
    assert(original);
    struct dvbridge_color mapped;
    struct dvbridge_hdr10_session session;
    struct dvbridge_context *context = dvbridge_create();
    const struct dvbridge_geometry geometry = {64, 64, 840, 0, 2160, 2160};
    assert(context);
    /* No L1 or creative blocks: reconstruction and a real source target exist. */
    assert(dvbridge_map_color(&mapped, m, bytes, false));
    assert(dvbridge_hdr10_session_init(&session, m, bytes));
    assert(session.target.hdr.max_luma == 10000);
    assert(!session.output.level6 && !session.output.max_cll && !session.output.max_fall);
    assert(!dvbridge_prepare(context, m, bytes, 0, geometry, false));
    assert(!memcmp(original, m, bytes));
    /* Native needs L1, not optional L2/L3/L8 or MaxCLL. */
    m->num_ext_blocks = 1;
    AVDOVIDmData *l1 = av_dovi_get_ext(m, 0);
    l1->level = 1; l1->l1.max_pq = 3000; l1->l1.avg_pq = 1000;
    memcpy(original, m, bytes);
    struct dvbridge_candidate *candidate = dvbridge_prepare(context, m, bytes, 0, geometry, false);
    assert(candidate);
    assert(dvbridge_map_color(&mapped, m, bytes, false));
    assert(dvbridge_hdr10_session_init(&session, m, bytes));
    assert(!memcmp(original, m, bytes));
    dvbridge_candidate_destroy(candidate);
    /* Essential reconstruction failure is not missing optional trims. */
    av_dovi_get_mapping(m)->curves[0].poly_order[0] = 3;
    assert(!dvbridge_map_color(&mapped, m, bytes, false));
    assert(!dvbridge_hdr10_session_init(&session, m, bytes));
    assert(!dvbridge_prepare(context, NULL, 0, 0, geometry, false));
    av_dovi_get_mapping(m)->curves[0].poly_order[0] = 1;
    av_dovi_get_header(m)->disable_residual_flag = 0;
    assert(!dvbridge_map_color(&mapped, m, bytes, false));
    assert(!dvbridge_prepare(context, m, bytes, 0, geometry, false));
    av_dovi_get_header(m)->disable_residual_flag = 1;
    /* Without L6 or source_max_pq no output target may be invented. */
    av_dovi_get_color(m)->source_max_pq = 0;
    assert(!dvbridge_hdr10_session_init(&session, m, bytes));
    dvbridge_destroy(context); av_free(original); av_free(m);
    puts("PASS: real operation inputs, optional absence and immutable source metadata");
}
