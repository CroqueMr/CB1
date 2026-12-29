/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "dvbridge_core.h"
#include "dvbridge_metadata.h"
#include "task3_fixture.h"
#include <stdio.h>

static void missing_l1(void)
{
    size_t bytes; AVDOVIMetadata *m=task3_fixture(&bytes);
    struct dvbridge_context *ctx=dvbridge_create(); assert(ctx);
    struct dvbridge_geometry g={3840,2160,0,0,3840,2160};
    AVDOVIColorMetadata *color=av_dovi_get_color(m);
    color->source_min_pq=7; color->source_max_pq=3079;
    m->num_ext_blocks=2;
    *av_dovi_get_ext(m,0)=(AVDOVIDmData){.level=6,.l6={.max_luminance=1000,
        .min_luminance=1,.max_cll=1000,.max_fall=400}};
    *av_dovi_get_ext(m,1)=(AVDOVIDmData){.level=5,.l5={.top_offset=276,.bottom_offset=276}};
    void *saved=av_memdup(m,bytes); assert(saved);
    struct dvbridge_candidate *c=dvbridge_prepare(ctx,m,bytes,0,g,false);
    assert(c && dvbridge_candidate_has_l5(c));
    unsigned count; const uint32_t *words=dvbridge_packets(c,&count); assert(count==1);
    uint8_t packet[128]; for(unsigned i=0;i<128;++i)packet[i]=words[i];
    assert(!dvbridge_dv_crc(packet,sizeof(packet)));
    const uint8_t *dm=packet+5;
    assert(AV_RB16(dm+64)==7 && AV_RB16(dm+66)==3079);
    /* Only the authored L5 goes on the wire. L6 is not scene analysis. */
    assert(AV_RB16(packet+3)==84 && dm[70]==1 && AV_RB32(dm+71)==8 && dm[75]==5);
    assert(!AV_RB32(dm+76) && AV_RB16(dm+80)==276 && AV_RB16(dm+82)==276);
    assert(!memcmp(saved,m,bytes) && dvbridge_commit(ctx,c));
    dvbridge_candidate_destroy(c); av_free(saved);

    /* Opening the OSD on a paused picture clears only the transmitted area. */
    dvbridge_set_overlay_visible(ctx,true);
    c=dvbridge_prepare(ctx,m,bytes,0,g,false); assert(c);
    words=dvbridge_packets(c,&count);
    assert(count==1 && words[5+1]==1 && words[5+70]==1 && words[5+75]==5);
    for(unsigned i=76;i<84;i++)assert(!words[5+i]);
    unsigned margins[4];
    assert(dvbridge_active_area(c,margins) && margins[2]==276 && margins[3]==276);
    assert(dvbridge_commit(ctx,c));
    dvbridge_candidate_destroy(c);
    dvbridge_set_overlay_visible(ctx,false);

    m->num_ext_blocks=1;
    assert(!dvbridge_prepare(ctx,m,bytes,1,g,false)); /* L6 alone carries no wire block. */
    m->num_ext_blocks=3;
    AVDOVIDmData *extra=av_dovi_get_ext(m,2);
    *extra=*av_dovi_get_ext(m,1);
    assert(!dvbridge_prepare(ctx,m,bytes,1,g,false));
    /* L2 still precedes L5 even when supplied last. */
    *extra=(AVDOVIDmData){.level=2,.l2={.target_max_pq=2081,.ms_weight=-1}};
    c=dvbridge_prepare(ctx,m,bytes,1,g,false); assert(c);
    words=dvbridge_packets(c,&count);
    assert(count==1 && words[5+70]==2 && words[5+75]==2 && words[5+94]==5);
    dvbridge_candidate_destroy(c);
    *extra=(AVDOVIDmData){.level=1,.l1={.max_pq=100,.avg_pq=101}};
    assert(!dvbridge_prepare(ctx,m,bytes,1,g,false));
    extra->l1.max_pq=4096;
    assert(!dvbridge_prepare(ctx,m,bytes,1,g,false));
    extra->l1.max_pq=3079;
    *av_dovi_get_ext(m,0)=*extra;
    assert(!dvbridge_prepare(ctx,m,bytes,1,g,false));
    dvbridge_destroy(ctx); av_free(m);
}

int main(void)
{
    missing_l1();
    size_t bytes; AVDOVIMetadata *m=task3_fixture(&bytes);
    struct dvbridge_context *context=dvbridge_create(); assert(context);
    struct dvbridge_geometry geometry={3840,2160,0,0,3840,2160};
    assert(!dvbridge_dv_bounds(m,bytes));
    assert(!dvbridge_prepare(context,m,bytes,0,geometry,false));
    m->num_ext_blocks=1;
    AVDOVIDmData *l1=av_dovi_get_ext(m,0);
    l1->level=1; l1->l1.max_pq=4095; l1->l1.avg_pq=3079;
    struct dvbridge_candidate *c=dvbridge_prepare(context,m,bytes,0,geometry,false); assert(c);
    uint32_t words[512]; memcpy(words,dvbridge_packets(c,NULL),sizeof(words)); dvbridge_candidate_destroy(c);
    AVDOVIDmData *e=av_dovi_get_ext(m,1); *e=*l1; m->num_ext_blocks=2;
    assert(!dvbridge_prepare(context,m,bytes,0,geometry,false));
    *e=(AVDOVIDmData){0}; e->level=42;
    assert(!dvbridge_prepare(context,m,bytes,0,geometry,false));
    e->level=2; e->l2.target_max_pq=3079;
    *av_dovi_get_ext(m,2)=*e; m->num_ext_blocks=3;
    assert(!dvbridge_prepare(context,m,bytes,0,geometry,false));
    *e=(AVDOVIDmData){0}; e->level=5; e->l5.left_offset=10; e->l5.right_offset=20;
    e->l5.top_offset=30; e->l5.bottom_offset=40; m->num_ext_blocks=2;
    c=dvbridge_prepare(context,m,bytes,0,geometry,false); assert(c);
    unsigned margins[4]; assert(dvbridge_active_area(c,margins));
    assert(margins[0]==10 && margins[1]==20 && margins[2]==30 && margins[3]==40);
    dvbridge_candidate_destroy(c);
    *av_dovi_get_ext(m,2)=*e; m->num_ext_blocks=3;
    assert(!dvbridge_prepare(context,m,bytes,0,geometry,false));
    m->num_ext_blocks=2; *e=(AVDOVIDmData){0}; e->level=8;
    e->dvbridge_raw_magic=0x41424456; e->dvbridge_original_length=12;
    e->dvbridge_original_bytes[11]=1;
    assert(!dvbridge_prepare(context,m,bytes,0,geometry,false));
    *e=(AVDOVIDmData){0}; e->level=8; e->dvbridge_raw_magic=0x41424456;
    e->dvbridge_original_length=25;
    for(int i=1;i<=11;++i) *av_dovi_get_ext(m,i)=*e;
    m->num_ext_blocks=12;
    c=dvbridge_prepare(context,m,bytes,0,geometry,false); assert(c);
    unsigned count; const uint32_t *packets=dvbridge_packets(c,&count);
    assert(count==4 && packets[3]*256+packets[4]==456);
    for(unsigned i=0;i<count;++i) {
        uint8_t packet[128]; for(unsigned j=0;j<128;++j) packet[j]=packets[i*128+j];
        assert(!dvbridge_dv_crc(packet,sizeof(packet)));
    }
    dvbridge_candidate_destroy(c);
    *av_dovi_get_ext(m,12)=*e; m->num_ext_blocks=13;
    c=dvbridge_prepare(context,m,bytes,0,geometry,false);assert(c);
    packets=dvbridge_packets(c,&count);assert(count==5 && packets[3]*256+packets[4]==490);
    dvbridge_candidate_destroy(c);
    *av_dovi_get_ext(m,13)=*e; m->num_ext_blocks=14;
    assert(!dvbridge_prepare(context,m,bytes,0,geometry,false));
    m->num_ext_blocks=1;
    c=dvbridge_prepare(context,m,bytes,0,geometry,false); assert(c);
    assert(!memcmp(words,dvbridge_packets(c,NULL),sizeof(words)));
    dvbridge_candidate_destroy(c); dvbridge_destroy(context); av_free(m);
    puts("PASS: native grammar, L5, four/five packet boundaries and no advance on rejection");
}
