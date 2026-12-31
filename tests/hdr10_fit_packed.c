/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "reference_test.h"
#include "cb1_hdr10_ai.h"

enum { W=3840,H=2080,R=2160 };
static const uint8_t gui[4][4]={{178,49,32,0},{32,160,224,128},{16,32,64,255},{240,128,64,127}};

static unsigned native_decodes;
bool __real_pl_render_image(pl_renderer renderer,const struct pl_frame *image,
                            const struct pl_frame *target,const struct pl_render_params *params);
bool __wrap_pl_render_image(pl_renderer renderer,const struct pl_frame *image,
                            const struct pl_frame *target,const struct pl_render_params *params)
{
    if(image->num_planes==2 && target->planes[0].texture->params.h==H)native_decodes++;
    return __real_pl_render_image(renderer,image,target,params);
}

static bool acquire(pl_gpu gpu,struct pl_frame *f){return true;}

static bool unexpected_fit(void *priv,const struct pl_frame *in,const struct pl_frame *target,
                           struct pl_frame *out,enum dvbridge_spatial_domain domain)
{
    assert(!"packed P010 must bypass the intermediate RGB scaler");
    return false;
}

/* Saturated red exceeds 1 before blending. The two halves distinguish Y flips. */
static struct pl_frame picture(pl_gpu gpu)
{
    struct pl_frame f={.num_planes=2,.crop={0,0,W,H},
        .repr={.sys=PL_COLOR_SYSTEM_BT_2020_NC,.levels=PL_COLOR_LEVELS_LIMITED,.bits={16,10,6}},
        .color={.primaries=PL_COLOR_PRIM_BT_2020,.transfer=PL_COLOR_TRC_PQ}};
    for(int p=0;p<2;p++){
        int h=H>>p;
        uint16_t *words=malloc(W*h*sizeof(*words));assert(words);
        for(int i=0;i<W*h;i++)
            words[i]=(p?(i&1?957:789):(i<W*h/2?379:607))<<6;
        pl_fmt fmt=pl_find_fmt(gpu,PL_FMT_UNORM,p+1,16,16,PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_LINEAR);
        assert(fmt);
        f.planes[p]=(struct pl_plane){.components=p+1,.component_mapping={p,p+1},
            .texture=pl_tex_create(gpu,pl_tex_params(.w=W>>p,.h=h,.format=fmt,
                .sampleable=true,.initial_data=words))};
        free(words);assert(f.planes[p].texture);
    }
    return f;
}

/* Kodi samples each LUT at (255*v+.5)/256. The two ramps make both
 * interpolated values analytic, including the BT.709 to BT.2020 matrix. */
static void check_row(int y,bool visible,const uint8_t pixels[4][4])
{
    const double m[][3]={{.6274,.3293,.0433},{.0691,.9195,.0114},{.0164,.088,.8956}};
    double luma=((y<R/2?379:607)-64)/876.0;
    double red=luma+1.4746*(957-512)/896.0,blue=luma+1.8814*(789-512)/896.0;
    double film[]={red,(luma-.2627*red-.0593*blue)/.678,blue};
    double rgb[4][3],l[4];
    for(int x=0;x<4;x++){
        double a=visible?gui[x][3]/255.0:0;
        for(int c=0;c<3;c++){
            double v=0;
            for(int j=0;j<3;j++)v+=m[c][j]*gui[x][j]/256.0;
            double background=y>=42 && y<2118?film[c]:0;
            rgb[x][c]=fmin(1,fmax(0,a*v*255/512+(1-a)*background));
        }
        l[x]=.2627*rgb[x][0]+.678*rgb[x][1]+.0593*rgb[x][2];
    }
    for(int x=0;x<4;x++){
        int c=x&1?0:2;
        double pair=rgb[x][c]-l[x]+rgb[x^1][c]-l[x^1];
        int yy=lround(256+3504*l[x]),cc=lround(2048+3584*pair/(2*(c?1.8814:1.4746)));
        const uint8_t expected[]={cc>>4,yy>>4,((cc&15)<<4)|(yy&15),255};
        if(memcmp(pixels[x],expected,4)){
            fprintf(stderr,"OSD=%d pixel %d,%d expected Y/C %d/%d, got %d/%d alpha %d\n",
                visible,x,y,yy,cc,(pixels[x][1]<<4)|(pixels[x][2]&15),
                (pixels[x][0]<<4)|(pixels[x][2]>>4),pixels[x][3]);
            assert(!"packed overlay differs from Kodi composition");
        }
    }
}

int main(void)
{
    struct reference_gpu gl=reference_gpu_create();pl_gpu gpu=gl.gl->gpu;
    GLint stages=0,features=0;
    if(pl_opengl_has_ext(gl.gl,"GL_KHR_shader_subgroup")){
        glGetIntegerv(0x9533,&stages);glGetIntegerv(0x9534,&features);
    }
    if(!(stages&GL_FRAGMENT_SHADER_BIT) || (features&0x81)!=0x81){reference_gpu_destroy(&gl);return 77;}
    struct dvbridge_retirement_owner *owner=dvbridge_retirement_owner_create(gpu);assert(owner);
    struct dvbridge_renderer *r=dvbridge_renderer_create_with_owner(owner);assert(r);
    dvbridge_renderer_set_optimized_dv(r,true);
    dvbridge_renderer_set_spatial_fit(r,unexpected_fit,NULL);
    struct pl_frame source=picture(gpu);
    struct dvbridge_geometry g={W,H,0,42,W,2076,W,R,.crop={0,0,W,H},
        .placement={0,42.25f,W,2117.75f},.linear_zoom=true};
    const struct dvbridge_policy policy={.mode=DVBRIDGE_MODE_STANDARD,.revision=1};
    const struct cb1_ai_result prediction={.id={1,1,1},.pts=0,
        .raw={.l1_max=3000,.l1_avg=1000,.l3_min=2048,.l3_max=2048,.l3_avg=2048}};
    pl_fmt rgba=pl_find_named_fmt(gpu,"rgba8");
    pl_fmt lut=pl_find_fmt(gpu,PL_FMT_FLOAT,1,16,32,PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_LINEAR);
    assert(rgba && lut);
    float d[256],q[256];
    for(int i=0;i<256;i++){d[i]=i/256.f;q[i]=i/512.f;}
    uint8_t *data=calloc(W*R,4);assert(data);
    for(int y=41;y<=42;y++)memcpy(data+(R-1-y)*W*4,gui,sizeof(gui));
    struct dvbridge_native_overlay osd={.rect={0,0,W,R},.optimized=true,
        .texture=pl_tex_create(gpu,pl_tex_params(.w=W,.h=R,.format=rgba,.sampleable=true,.initial_data=data)),
        .degamma=pl_tex_create(gpu,pl_tex_params(.w=256,.h=1,.format=lut,.sampleable=true,.initial_data=d)),
        .pq=pl_tex_create(gpu,pl_tex_params(.w=256,.h=1,.format=lut,.sampleable=true,.initial_data=q))};
    free(data);assert(osd.texture && osd.degamma && osd.pq);
    pl_tex target=pl_tex_create(gpu,pl_tex_params(.w=W,.h=R,.format=rgba,.renderable=true));assert(target);
    GLuint fbo;assert(pl_opengl_unwrap(gpu,target,NULL,NULL,&fbo));
    uint8_t packets[4][W*4];
    for(int flip=0;flip<2;flip++)for(int overlay=0;overlay<2;overlay++){
        assert(dvbridge_render_hdr10_ai_packed_overlay(r,&policy,&prediction,&source,&g,
            target,fbo,flip,overlay?&osd:NULL));
        assert(dvbridge_render_dv_policy_resolve(r,target,fbo,flip));
        const struct dvbridge_dv_policy_output *out=dvbridge_render_dv_policy_output(r);
        assert(out && !out->intermediate && out->value.l1[1]==3000 && out->value.l1[2]==1000);
        glBindFramebuffer(GL_READ_FRAMEBUFFER,fbo);
        for(int y=0;y<4;y++){
            uint8_t row[W*4];
            glReadPixels(0,flip?R-1-y:y,W,1,GL_RGBA,GL_UNSIGNED_BYTE,row);
            if(!flip && !overlay)memcpy(packets[y],row,sizeof(row));
            else assert(!memcmp(packets[y],row,sizeof(row)));
        }
        const int probes[]={41,42,43,2117,2118};
        for(int i=0;i<5;i++){
            int y=probes[i];uint8_t pixels[4][4];
            glReadPixels(0,flip?R-1-y:y,4,1,GL_RGBA,GL_UNSIGNED_BYTE,pixels);
            check_row(y,overlay && y<=42,pixels);
        }
        glBindFramebuffer(GL_READ_FRAMEBUFFER,0);assert(glGetError()==GL_NO_ERROR);
        dvbridge_render_dv_policy_cancel(r);glFinish();
        assert(dvbridge_render_dv_policy_poll(r)==DVBRIDGE_DV_IDLE);
    }
    /* Unscaled, cropped source. A source acquisition callback requires the
     * historical native decode, providing an independent packed reference. */
    g=(struct dvbridge_geometry){W,H,0,40,W,H,W,R,.crop={0,0,W,H},.placement={0,40,W,R-40}};
    uint8_t *control=malloc(W*R*4),*actual=malloc(W*R*4);assert(control && actual);
    for(int fast=0;fast<2;fast++){
        source.acquire=fast?NULL:acquire;
        native_decodes=0;
        assert(dvbridge_render_hdr10_ai_packed_overlay(r,&policy,&prediction,&source,&g,
            target,fbo,true,&osd));
        assert(dvbridge_render_dv_policy_resolve(r,target,fbo,true));
        glBindFramebuffer(GL_READ_FRAMEBUFFER,fbo);
        glReadPixels(0,0,W,R,GL_RGBA,GL_UNSIGNED_BYTE,fast?actual:control);
        glBindFramebuffer(GL_READ_FRAMEBUFFER,0);assert(glGetError()==GL_NO_ERROR);
        assert(native_decodes==(fast?0:1));
        dvbridge_render_dv_policy_cancel(r);glFinish();
        assert(dvbridge_render_dv_policy_poll(r)==DVBRIDGE_DV_IDLE);
    }
    assert(!memcmp(control,actual,W*R*4));
    free(control);free(actual);
    pl_tex_destroy(gpu,&target);
    pl_tex_destroy(gpu,&osd.texture);pl_tex_destroy(gpu,&osd.degamma);pl_tex_destroy(gpu,&osd.pq);
    for(int p=0;p<2;p++)pl_tex_destroy(gpu,&source.planes[p].texture);
    dvbridge_renderer_destroy(r);assert(dvbridge_retirement_owner_destroy(&owner));
    reference_gpu_destroy(&gl);
}
