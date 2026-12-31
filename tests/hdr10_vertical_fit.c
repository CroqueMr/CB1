/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "reference_test.h"
#include "cb1_hdr10_ai.h"

enum { W=3840, H=2080, RASTER=2160, STRIP=16 };
struct probe { pl_gpu gpu; unsigned calls; float rows[H][STRIP][4]; };

static void read_strip(pl_gpu gpu,pl_tex tex,int height,void *pixels)
{
    GLuint fbo;
    GLint saved;
    assert(tex->params.format->component_depth[0]==32);
    assert(pl_opengl_unwrap(gpu,tex,NULL,NULL,&fbo));
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING,&saved);
    glBindFramebuffer(GL_READ_FRAMEBUFFER,fbo);
    glReadPixels(0,0,STRIP,height,GL_RGBA,GL_FLOAT,pixels);
    glBindFramebuffer(GL_READ_FRAMEBUFFER,saved);
    assert(glGetError()==GL_NO_ERROR);
}

/* Read the native FP32 decode before the player's spatial filter. */
static bool probe_native(void *priv,const struct pl_frame *image,const struct pl_frame *target,
                         struct pl_frame *out,enum dvbridge_spatial_domain domain)
{
    struct probe *p=priv;
    assert(domain==DVBRIDGE_SPATIAL_COLOR && image->num_planes==1);
    assert(image->planes[0].texture->params.h==H);
    read_strip(p->gpu,image->planes[0].texture,H,p->rows);
    p->calls++;
    return false;
}

static struct pl_frame pattern(pl_gpu gpu)
{
    struct pl_frame source={.num_planes=2,.crop={0,0,W,H},
        .repr={.sys=PL_COLOR_SYSTEM_BT_2020_NC,.levels=PL_COLOR_LEVELS_LIMITED,
            .bits={.sample_depth=16,.color_depth=10,.bit_shift=6}},
        .color={.primaries=PL_COLOR_PRIM_BT_2020,.transfer=PL_COLOR_TRC_PQ}};
    for(int p=0;p<2;p++){
        int w=p?W/2:W,h=p?H/2:H,c=p?2:1;
        uint16_t *words=malloc((size_t)w*h*c*sizeof(*words));assert(words);
        for(int y=0;y<h;y++)for(int x=0;x<w*c;x++){
            unsigned code=p?64+(y*319+x*131)%897:x<4?64+876*(y&1):64+(y+x*63)%877;
            words[y*w*c+x]=code<<6;
        }
        pl_fmt fmt=pl_find_fmt(gpu,PL_FMT_UNORM,c,16,16,PL_FMT_CAP_SAMPLEABLE|PL_FMT_CAP_LINEAR);
        assert(fmt);
        source.planes[p]=(struct pl_plane){.components=c,.component_mapping={p,p+1},
            .texture=pl_tex_create(gpu,pl_tex_params(.w=w,.h=h,.format=fmt,.sampleable=true,.initial_data=words))};
        free(words);assert(source.planes[p].texture);
    }
    return source;
}

int main(void)
{
    struct reference_gpu gl=reference_gpu_create();
    pl_gpu gpu=gl.gl->gpu;
    struct pl_frame source=pattern(gpu);
    struct probe p={.gpu=gpu};
    const struct dvbridge_policy policy={.mode=DVBRIDGE_MODE_STANDARD,.revision=1};
    const struct cb1_ai_result prediction={.id={1,1,1},.pts=0,
        .raw={.l1_min=0,.l1_max=3000,.l1_avg=1000,.l3_min=2048,.l3_max=2048,.l3_avg=2048}};
    struct dvbridge_geometry g={W,H,0,42,W,2076,W,RASTER,.crop={0,0,W,H},.placement={0,42.25f,W,2117.75f}};
    for(int i=0;i<2;++i){
        struct dvbridge_retirement_owner *owner=dvbridge_retirement_owner_create(gpu);assert(owner);
        struct dvbridge_renderer *r=dvbridge_renderer_create_with_owner(owner);assert(r);
        dvbridge_renderer_set_optimized_dv(r,true);
        dvbridge_renderer_set_spatial_fit(r,probe_native,&p);
        g.linear_zoom=i!=0;
        assert(dvbridge_renderer_can_fit_hdr10_rows(r,&source,g)==g.linear_zoom);
        if(g.linear_zoom){
            struct dvbridge_geometry other=g;
            other.crop[1]=0.5f;
            assert(!dvbridge_renderer_can_fit_hdr10_rows(r,&source,other));
            other=g; other.y++;
            assert(!dvbridge_renderer_can_fit_hdr10_rows(r,&source,other));
            struct pl_frame shifted=source;
            shifted.planes[1].shift_x=-0.5f;
            assert(!dvbridge_renderer_can_fit_hdr10_rows(r,&shifted,g));
            shifted=source; shifted.planes[0].flipped=true;
            assert(!dvbridge_renderer_can_fit_hdr10_rows(r,&shifted,g));
            shifted=source; shifted.repr.bits.color_depth=12;
            assert(!dvbridge_renderer_can_fit_hdr10_rows(r,&shifted,g));
            dvbridge_renderer_set_optimized_dv(r,false);
            assert(!dvbridge_renderer_can_fit_hdr10_rows(r,&source,g));
            dvbridge_renderer_set_optimized_dv(r,true);
        }
        pl_tex result=dvbridge_render_hdr10_ai_rgb(r,&policy,&prediction,&source,&g);
        assert(p.calls==1);
        if(!i)assert(!result);
        else{
            assert(result && result->params.w==W && result->params.h==RASTER);
            float rows[RASTER][STRIP][4];
            read_strip(gpu,result,RASTER,rows);
            double worst=0;
            for(int y=0;y<RASTER;y++){
                double sy=(y+.5-g.placement[1])*H/(g.placement[3]-g.placement[1])-.5;
                sy=fmin(H-1,fmax(0,sy));
                int a=(int)sy,b=a<H-1?a+1:a;
                for(int x=0;x<STRIP;x++)for(int c=0;c<3;c++){
                    double ref=(1-(sy-a))*p.rows[a][x][c]+(sy-a)*p.rows[b][x][c];
                    assert(isfinite(ref) && isfinite(rows[y][x][c]) && rows[y][x][3]==1);
                    if(y<g.y || y>=g.y+g.height)assert(rows[y][x][c]==0);
                    else worst=fmax(worst,fabs(rows[y][x][c]-ref));
                }
            }
            printf("maximum PQ error %.9f\n",worst);
            /* Less than one 12-bit PQ step, even at alternating row edges. */
            assert(worst<1.0/4095);
        }
        dvbridge_render_dv_policy_cancel(r);
        glFinish();
        assert(dvbridge_render_dv_policy_poll(r)==DVBRIDGE_DV_IDLE);
        dvbridge_renderer_destroy(r);
        assert(dvbridge_retirement_owner_destroy(&owner));
    }
    for(int k=0;k<2;k++)pl_tex_destroy(gpu,&source.planes[k].texture);
    reference_gpu_destroy(&gl);
}
