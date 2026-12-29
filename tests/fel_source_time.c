/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Independent native EL packets, with the established VAAPI test boundary. */
#define main legacy_fel_queue_checks
#include "fel_queue.c"
#undef main
#define submit_source dvbridge_fel_submit_layers

static void nonkey_dispositions(AVBufferRef *device)
{
    AVCodecParameters *p=avcodec_parameters_alloc();assert(p);
    p->codec_type=AVMEDIA_TYPE_VIDEO;p->codec_id=AV_CODEC_ID_HEVC;
    struct dvbridge_fel *f=dvbridge_fel_create_layers(p,p,(AVRational){1,1000000});
    avcodec_parameters_free(&p);assert(f&&dvbridge_fel_device(f,device));
    for(int i=0;i<24;++i) {
        AVPacket *packet=av_packet_alloc();assert(packet);
        const size_t slice=15+i%3;
        assert(av_new_packet(packet,sizeof(seek_config)+slice)==0);
        memcpy(packet->data,seek_config,sizeof(seek_config));
        memcpy(packet->data+sizeof(seek_config),seek_base[i%3],slice);
        packet->pts=packet->dts=1000+i;
        struct dvbridge_fel_source source={100+i,100+i,{1,90000},1,true};
        if(!i) {
            struct dvbridge_fel_source earlier={AV_NOPTS_VALUE,100,{1,90000},1,false};
            assert(submit_source(f,packet,&earlier));
            source.enhancement_pts=AV_NOPTS_VALUE;
        }
        assert(submit_source(f,i?packet:NULL,&source));av_packet_free(&packet);
        AVFrame *frame=NULL;
        assert(dvbridge_fel_take(f,100+i,&frame)==2&&!frame);
    }
    assert(f->synchronizing && !f->num_times && !f->num_packets);
    dvbridge_fel_destroy(f);
}

static void restart(struct dvbridge_fel *f, AVPacket *packet)
{
    AVFrame *frame = NULL;
    reorder_depth = 2;
    for (unsigned epoch = 1; epoch <= 2; ++epoch) {
        dvbridge_fel_reset(f);
        const unsigned before = submissions;
        for (int i = 0; i < 6; ++i) {
            struct dvbridge_fel_source src = {100+i, 100+i, {1,90000}, epoch, true};
            assert(submit_source(f, packet, &src));
        }
        assert(submissions == before);
        for (int i = 0; i < 2; ++i) {
            assert(dvbridge_fel_take(f, 100+i, &frame) == 1 && frame->pts == 100+i);
            assert(submissions == before + 3 + i && f->num_packets == 3 - i);
            av_frame_free(&frame);
        }
        if (epoch == 1)
            continue; // Reset with both queued packets and reordered pictures.
        assert(dvbridge_fel_drain(f, NULL));
        for (int i = 2; i < 6; ++i) {
            assert(dvbridge_fel_take(f, 100+i, &frame) == 1 && frame->pts == 100+i);
            av_frame_free(&frame);
        }
        assert(dvbridge_fel_exhausted(f) && !f->packet_bytes);
    }
    reorder_depth = 0;
    dvbridge_fel_reset(f);

    for (int i = 0; i < 3; ++i) {
        struct dvbridge_fel_source src = {100+i, 100+i, {1,90000}, 3, true};
        assert(submit_source(f, packet, &src));
    }
    const unsigned before = submissions;
    assert(take_source(f, 100, &frame, true) == 3 && !frame);
    assert(submissions == before && !f->el_started);
    assert(dvbridge_fel_take(f, 101, &frame) == 1 && frame->pts == 101);
    assert(submissions == before + 3 && !f->num_packets);
    av_frame_free(&frame);
    assert(dvbridge_fel_take(f, 102, &frame) == 1 && frame->pts == 102);
    av_frame_free(&frame);
    dvbridge_fel_reset(f);

    for (unsigned i = 0; i < QUEUE_MAX + 2; ++i) {
        struct dvbridge_fel_source src = {100+i, 100+i, {1,90000}, 4, true};
        assert(submit_source(f, packet, &src));
        if (i == 1) {
            assert(dvbridge_fel_take(f, 100, &frame) == 1 && frame->pts == 100);
            av_frame_free(&frame);
        }
    }
    assert(f->num_frames == QUEUE_MAX && f->num_packets == 1);
    for (unsigned i = 1; i < QUEUE_MAX + 2; ++i) {
        assert(dvbridge_fel_take(f, 100+i, &frame) == 1 && frame->pts == 100+i);
        if (i <= QUEUE_MAX)
            assert(f->num_packets == 1);
        av_frame_free(&frame);
    }
    assert(!f->num_packets && !f->packet_bytes && !f->num_frames);
    dvbridge_fel_reset(f);
}

int main(void)
{
    for (int offset=-1000;offset<=0;offset+=1000)
    for (int primer=0;primer<2;++primer) {
        count=0;end=false;
        AVCodecParameters *p=avcodec_parameters_alloc();assert(p);
        p->codec_type=AVMEDIA_TYPE_VIDEO;p->codec_id=AV_CODEC_ID_HEVC;
        struct dvbridge_fel *f=dvbridge_fel_create_layers(p,p,(AVRational){1,1000000});
        avcodec_parameters_free(&p);assert(f);
        AVBufferRef *device=av_buffer_allocz(sizeof(AVHWDeviceContext));assert(device);
        ((AVHWDeviceContext*)device->data)->type=AV_HWDEVICE_TYPE_VAAPI;
        assert(dvbridge_fel_device(f,device));
        if(offset==-1000&&!primer)nonkey_dispositions(device);
        AVPacket *packet=av_packet_alloc();assert(packet);
        assert(av_new_packet(packet,sizeof(synthetic_paired))==0);
        memcpy(packet->data,synthetic_paired,sizeof(synthetic_paired));
        AVBSFContext *fixture_split=NULL;
        assert(av_bsf_list_parse_str("dovi_split=mode=el",&fixture_split)==0);
        fixture_split->par_in->codec_id=AV_CODEC_ID_HEVC;
        fixture_split->time_base_in=(AVRational){1,90000};
        assert(av_bsf_init(fixture_split)==0);
        assert(av_bsf_send_packet(fixture_split,packet)==0);
        assert(av_bsf_receive_packet(fixture_split,packet)==0);
        av_bsf_free(&fixture_split);
        if (!offset && !primer)
            restart(f, packet);
        const int64_t base[]={103,101,102},kodi[]={3000,1000,2000};
        for(int i=0;i<3;++i) {
            packet->pts=packet->dts=kodi[i];
            struct dvbridge_fel_source source={base[i]+offset,101+i+offset,{1,90000},1,!(primer&&i==0)};
            assert(submit_source(f,packet,&source));
        }
        for(int i=1;i<=3;++i) {
            AVFrame *frame=NULL;
            int result=dvbridge_fel_take(f,100+i+offset,&frame);
            if(result!=1 && !(primer&&i==3))
                fprintf(stderr,"source test offset=%d primer=%d picture=%d result=%d failed=%d maps=%u packets=%u frames=%u\n",offset,primer,i,result,f->failed,f->num_times,f->num_packets,f->num_frames);
            if(primer&&i==3)assert(result==2&&!frame);
            else {assert(result==1&&frame&&frame->pts==100+i+offset);av_frame_free(&frame);}
        }
        if(primer) {
            packet->pts=packet->dts=3000;
            struct dvbridge_fel_source late={103+offset,104+offset,{1,90000},1,true};
            assert(!submit_source(f,packet,&late));
        }
        packet->pts=packet->dts=4000;
        struct dvbridge_fel_source stale={104+offset,104+offset,{1,90000},2,true};
        assert(!submit_source(f,packet,&stale));
        dvbridge_fel_reset(f);
        assert(submit_source(f,packet,&stale));
        AVFrame *frame=NULL;
        assert(dvbridge_fel_take(f,104+offset,&frame)==1&&frame&&frame->pts==104+offset);
        av_frame_free(&frame);
        dvbridge_fel_reset(f);
        // An EL-only terminal unit can satisfy a previously accepted BL.
        struct dvbridge_fel_source head={501,500,{1,90000},3,true};
        packet->pts=packet->dts=5000;
        assert(submit_source(f,packet,&head));
        struct dvbridge_fel_source tail={AV_NOPTS_VALUE,501,{1,90000},3,false};
        assert(submit_source(f,packet,&tail));
        assert(dvbridge_fel_take(f,501,&frame)==1&&frame&&frame->pts==501);
        av_frame_free(&frame);
        assert(dvbridge_fel_drain(f, NULL));
        dvbridge_fel_reset(f);
        // A prior EL anchor does not make an absent EL mandatory for a zero-residual RPU.
        f->source_timed = true;
        f->source_epoch = 4;
        f->source_clock = (AVRational){1, 90000};
        f->synchronizing = false;
        f->anchor_pts = 500;
        const struct dvbridge_fel_source mel = {501, AV_NOPTS_VALUE, {1, 90000}, 4, true};
        assert(submit_source(f, NULL, &mel));
        assert(take_source(f, 501, &frame, true) == 3 && !frame);
        f->el_started = true;
        const struct dvbridge_fel_source later_mel = {502, AV_NOPTS_VALUE, {1, 90000}, 4, true};
        assert(submit_source(f, NULL, &later_mel));
        assert(take_source(f, 502, &frame, true) == 3 && !frame);
        dvbridge_fel_reset(f);
        // A genuinely decoded leading picture is exact despite a later RAP PTS.
        f->source_timed=true;f->anchor_pts=100;f->num_times=1;
        f->times[0].order=99;f->times[0].pts=9000;f->times[0].presentable=true;
        f->frames[0]=av_frame_alloc();assert(f->frames[0]);
        f->frames[0]->pts=99;f->num_frames=1;
        assert(dvbridge_fel_take(f,9000,&frame)==1&&frame&&frame->pts==9000);
        av_frame_free(&frame);
        // Proven absent acquisition picture, not a missing in-range pair.
        f->output_order=AV_NOPTS_VALUE;f->num_times=1;
        f->times[0].order=99;f->times[0].pts=9001;f->times[0].presentable=true;
        assert(dvbridge_fel_take(f,9001,&frame)==0&&!frame);
        f->output_order=102;f->failed=true;
        assert(dvbridge_fel_take(f,9001,&frame)==-1&&!frame);
        f->failed=false;
        assert(dvbridge_fel_take(f,9001,&frame)==2&&!frame);
        f->num_times=1;
        f->times[0].order=101;f->times[0].pts=9002;f->times[0].presentable=true;
        assert(dvbridge_fel_take(f,9002,&frame)==-1&&!frame);
        av_packet_free(&packet);
        dvbridge_fel_destroy(f);av_buffer_unref(&device);
    }
    puts("PASS: independent source times, immutable primer and explicit epoch reset");
}
