/* SPDX-License-Identifier: MIT */
#include "reference_test.h"
#include "dvbridge_gl_frame.h"

/* Instrument the actual driver operations and renderer dispatches in the
 * standalone EGL test only. The linked production library is unmodified. */
static unsigned uploads, readbacks, passes;
static double adaptive_pts;
extern bool __real_pl_cb1_adaptive_advance(struct pl_cb1_adaptive_curve *,struct pl_cb1_hdr_mapping,double);
bool __wrap_pl_cb1_adaptive_advance(struct pl_cb1_adaptive_curve *curve,struct pl_cb1_hdr_mapping m,double pts)
{
    adaptive_pts=pts;
    return __real_pl_cb1_adaptive_advance(curve,m,pts);
}
static PFNGLTEXSUBIMAGE2DPROC tex_sub_image;
static PFNGLREADPIXELSPROC read_pixels;

static void GL_APIENTRY observe_upload(GLenum target, GLint level, GLint x, GLint y,
    GLsizei width, GLsizei height, GLenum format, GLenum type, const void *data)
{
    if (width == 4096 && height == 1 && format == GL_RED && type == GL_FLOAT)
        uploads++;
    tex_sub_image(target,level,x,y,width,height,format,type,data);
}
static void GL_APIENTRY observe_read(GLint x, GLint y, GLsizei w, GLsizei h,
                                     GLenum fmt, GLenum type, void *data)
{
    readbacks++;
    read_pixels(x,y,w,h,fmt,type,data);
}
extern __eglMustCastToProperFunctionPointerType __real_eglGetProcAddress(const char *);
__eglMustCastToProperFunctionPointerType __wrap_eglGetProcAddress(const char *name)
{
    __eglMustCastToProperFunctionPointerType fn=__real_eglGetProcAddress(name);
    if (fn && !strcmp(name,"glTexSubImage2D")) {
        tex_sub_image=(PFNGLTEXSUBIMAGE2DPROC)fn;
        return (__eglMustCastToProperFunctionPointerType)observe_upload;
    }
    if (fn && !strcmp(name,"glReadPixels")) {
        read_pixels=(PFNGLREADPIXELSPROC)fn;
        return (__eglMustCastToProperFunctionPointerType)observe_read;
    }
    return fn;
}
static void count_pass(void *p,const struct pl_render_info *info)
{
    (void)p; (void)info; passes++;
}
extern bool __real_pl_render_image(pl_renderer,const struct pl_frame *,const struct pl_frame *,
                                  const struct pl_render_params *);
bool __wrap_pl_render_image(pl_renderer rr,const struct pl_frame *src,const struct pl_frame *dst,
                            const struct pl_render_params *params)
{
    struct pl_render_params observed=*params;
    observed.info_callback=count_pass;
    return __real_pl_render_image(rr,src,dst,&observed);
}
extern bool __real_pl_render_image_cb1_curve_peak(pl_renderer,const struct pl_frame *,const struct pl_frame *,
                                             const struct pl_render_params *,const struct pl_cb1_luminance_curve *,
                                               pl_buf,const float[4]);
bool __wrap_pl_render_image_cb1_curve_peak(pl_renderer rr,const struct pl_frame *src,const struct pl_frame *dst,
                                      const struct pl_render_params *params,const struct pl_cb1_luminance_curve *curve,
                                           pl_buf peak,const float rect[4])
{
    struct pl_render_params observed=*params;
    observed.info_callback=count_pass;
    return __real_pl_render_image_cb1_curve_peak(rr,src,dst,&observed,curve,peak,rect);
}

static double pq_code(double nits)
{
    double x=pow(nits/10000.,2610./16384.);
    return pow((3424./4096.+2413./128.*x)/(1+2392./128.*x),2523./32.);
}
static double pq_nits(double code)
{
    double x=pow(code,32./2523.);
    return 10000.*pow(fmax(x-3424./4096.,0)/(2413./128.-2392./128.*x),16384./2610.);
}

static void check_config(void)
{
    struct dvbridge_curve_config c = {.target_nits=100, .sdr_white_nits=203};
    assert(dvbridge_curve_validate(&c));
    c.num_points=3;
    c.points[1]=(struct dvbridge_curve_point){50,25};
    c.points[2]=(struct dvbridge_curve_point){100,100};
    assert(dvbridge_curve_validate(&c));
    assert(fabsf(dvbridge_sample_luminance_curve(&c,50,false)-50)<.01f);
    assert(fabsf(dvbridge_sample_luminance_curve(&c,50,true)-25)<.01f);
    c.points[1].source_nits=100;
    assert(!dvbridge_curve_validate(&c));
    c.points[1].source_nits=NAN;
    assert(!dvbridge_curve_validate(&c));
    c.points[1].source_nits=50;
    c.points[1].output_nits=101;
    assert(!dvbridge_curve_validate(&c));

    // Build the actual editor's reference knots from the native sampler.
    const float hdr_points[]={0,100,203,1000,2000,4000,10000};
    const float sdr_points[]={0,10,25,50,100};
    for (int input=0;input<2;input++) for (int output=0;output<2;output++) {
        const float peaks[]={100,200,600,1000,2300};
        for (unsigned p=0;p<sizeof(peaks)/sizeof(peaks[0]);p++) {
            if (!output && peaks[p]>500) continue;
            struct dvbridge_curve_config ref={.source_hdr=input,.output_hdr10=output,
                .target_nits=peaks[p],.sdr_white_nits=fminf(203,peaks[p])};
            const unsigned count=input?7:5;
            const float *nodes=input?hdr_points:sdr_points;
            for (unsigned i=0;i<count;i++) {
                float nits=i?dvbridge_sample_luminance_curve(&ref,nodes[i],false):0;
                ref.points[i]=(struct dvbridge_curve_point){nodes[i],nits};
            }
            ref.num_points=count;
            assert(dvbridge_curve_validate(&ref));
            if (!input && output && peaks[p]>203)
                assert(fabsf(ref.points[count-1].output_nits-203)<.1f);
        }
    }
}

/* The editor spans absolute PQ 0..10000 even when the movie is mastered
 * to a smaller display. A and B must both prepare on that same frame. */
static void check_editor_hdr_preview(pl_gpu gpu, struct dvbridge_renderer *renderer)
{
    float samples[3][4];
    const float in_nits[]={0,500,2300};
    for (unsigned i=0;i<3;i++) {
        float q=pq_code(in_nits[i]);
        memcpy(samples[i],(float[4]){q,q,q,1},sizeof(samples[i]));
    }
    pl_tex input=reference_texture(gpu,3,1,&samples[0][0]);
    pl_tex output=reference_texture(gpu,3,1,NULL);
    struct pl_frame source=reference_frame(input,3,1);
    source.repr=pl_color_repr_rgb;
    source.repr.alpha=PL_ALPHA_NONE;
    source.color=pl_color_space_hdr10;
    source.color.hdr.max_luma=2300;
    const struct dvbridge_identity id={7,1,12};
    const struct dvbridge_geometry geo={3,1,0,0,3,1,3,1};
    struct dvbridge_curve_config c={.revision=12,.source_hdr=true,.target_nits=100,
        .sdr_white_nits=203,.points={{0,0},{1000,10},{2500,25},{5000,50},{10000,100}}};
    float a[3][4],b[3][4],again[3][4];
    const struct dvbridge_policy base = {.revision=12,.mode=DVBRIDGE_MODE_SDR,
        .sdr={.preset=DVBRIDGE_SDR_REFERENCE,.gamut=DVBRIDGE_GAMUT_BT2020}};
    assert(dvbridge_render_sdr_policy_rgb(renderer,&base,&id,&source,NULL,0,0,0,geo));
    assert(dvbridge_render_sdr_policy_resolve(renderer,output,false,false,16));
    reference_read(gpu,output,0,0,3,1,&a[0][0]);
    c.num_points=5;
    assert(dvbridge_render_circuit_curve(renderer,&base,&c,&id,&source,0,geo,output,false,false,16));
    assert(dvbridge_render_policy_output(renderer)->container.primaries==PL_COLOR_PRIM_BT_2020);
    reference_read(gpu,output,0,0,3,1,&b[0][0]);
    assert(b[0][0]<.001f && b[1][0]>b[0][0] && b[2][0]>b[1][0]);
    assert(fabsf(a[1][0]-b[1][0])>.01f);
    c.num_points=0;
    assert(dvbridge_render_circuit_curve(renderer,&base,&c,&id,&source,0,geo,output,false,false,16));
    reference_read(gpu,output,0,0,3,1,&again[0][0]);
    assert(!memcmp(a,again,sizeof(a)));
    c.target_nits=200;
    c.sdr_gamma=2.2f;
    c.gamut=DVBRIDGE_GAMUT_BT709;
    assert(dvbridge_render_circuit_curve(renderer,&base,&c,&id,&source,0,geo,output,false,false,16));
    const struct dvbridge_hdr10_policy_output *current=dvbridge_render_policy_output(renderer);
    assert(current && current->container.hdr.max_luma==200 &&
           current->container.primaries==PL_COLOR_PRIM_BT_709 &&
           current->container.transfer==PL_COLOR_TRC_GAMMA22);
    c.target_nits=100;
    c.sdr_gamma=2.4f;
    c.gamut=DVBRIDGE_GAMUT_BT2020;
    c.conversion_preset=true;
    c.hdr_mapping=(struct pl_cb1_hdr_mapping){.mode=PL_CB1_BASE_BT2446A,.source_peak=1000,.target_peak=100};
    assert(dvbridge_render_circuit_curve(renderer,&base,&c,&id,&source,0,geo,output,false,false,16));
    reference_read(gpu,output,0,0,3,1,&b[0][0]);
    for (unsigned i=1;i<3;i++) {
        const float expected=pl_cb1_standard_mapping_sample(PL_CB1_BASE_BT2446A,in_nits[i]);
        assert(fabsf(b[i][0]-powf(expected/100,1/2.4f))<.004f);
    }
    pl_tex_destroy(gpu,&output);pl_tex_destroy(gpu,&input);
}

/* Scalar spline for a neutral PQ source with a known mastering display.
 * This does not use the GPU LUT or its calibration/sampling code. */
static double reference_nits(double source_peak, double target_peak, double input_nits)
{
    struct pl_tone_map_params p={
        .function=&pl_tone_map_spline,.constants=pl_color_map_default_params.tone_constants,
        .input_scaling=PL_HDR_PQ,.output_scaling=PL_HDR_PQ,
        .input_max=pq_code(source_peak),.output_max=pq_code(target_peak),
    };
    return pq_nits(pl_tone_map_sample(pq_code(input_nits),&p));
}

static void check_hdr_variants(pl_gpu gpu, struct dvbridge_renderer *r)
{
    const float samples[]={.75f,.75f,.75f,1};
    pl_tex input=reference_texture(gpu,1,1,samples);
    pl_tex output=reference_texture(gpu,1,1,NULL);
    struct pl_frame source=reference_frame(input,1,1);
    source.repr=pl_color_repr_rgb;
    source.repr.alpha=PL_ALPHA_NONE;
    source.color=cb1_hlg_reference_color(PL_COLOR_TRC_HLG);
    source.color.hdr.max_luma=350;
    const struct dvbridge_geometry geo={1,1,0,0,1,1,1,1};
    const struct dvbridge_identity id={2,1,9};
    const double scene=(exp((.75-.55991073)/.17883277)+.28466892)/12.;
    const float hlg_nits=1000*pow(scene,1.2);
    for (int hdr=0; hdr<2; hdr++) {
        struct dvbridge_curve_config c={.revision=9,.source_hdr=true,.output_hdr10=hdr,
            .target_nits=hdr?600:100,.sdr_white_nits=203,.num_points=3,
            .points={{0,0},{hlg_nits,20},{10000,hdr?600:100}}};
        const struct pl_frame immutable=source;
        assert(dvbridge_render_curve(r,&c,&id,&source,geo,output,false,false,16));
        float pixels[4]; reference_read(gpu,output,0,0,1,1,pixels);
        double nits=hdr?pq_nits(pixels[0]):100*pow(pixels[0],2.4);
        // Q is anchored on the fixed 10000-nit reference. HLG's native
        // 1000-nit reference has a different response before applying Q.
        double knot=reference_nits(10000,c.target_nits,hlg_nits);
        double actual=reference_nits(1000,c.target_nits,hlg_nits);
        double expected=actual<=knot ? 20*actual/knot :
            20+(c.target_nits-20)*(actual-knot)/(c.target_nits-knot);
        fprintf(stderr,"HLG target %.0f expected %.6f got %.6f nits\n",c.target_nits,expected,nits);
        assert(fabs(nits-expected)/c.target_nits < 1e-5);
        assert(!memcmp(&source,&immutable,sizeof(source)));
    }
    struct dvbridge_curve_config p3={.revision=9,.source_hdr=true,.output_hdr10=true,
        .target_nits=600,.sdr_white_nits=203,.gamut=DVBRIDGE_GAMUT_P3_D65};
    const struct dvbridge_policy hdr10={.mode=DVBRIDGE_MODE_HDR10_EXPERT,.revision=9};
    assert(dvbridge_render_circuit_curve(r,&hdr10,&p3,&id,&source,0,geo,output,false,false,16));
    const struct dvbridge_hdr10_policy_output *hdr_output=dvbridge_render_policy_output(r);
    assert(hdr_output && hdr_output->nominal_target.primaries==PL_COLOR_PRIM_DISPLAY_P3 &&
           hdr_output->container.primaries==PL_COLOR_PRIM_BT_2020);
    source.color=cb1_hlg_reference_color(PL_COLOR_TRC_PQ);
    struct dvbridge_curve_config c={.revision=9,.source_hdr=true,.target_nits=100,.sdr_white_nits=203,
        .num_points=3,.points={{0,0},{100,20},{10000,100}}};
    for (int hdr=0; hdr<2; hdr++) {
        c.output_hdr10=hdr;
        c.target_nits=hdr?600:100;
        c.points[2].output_nits=c.target_nits;
        float previous=0;
        for (unsigned scene_index=0; scene_index<2; scene_index++) {
            for(int channel=0; channel<3; channel++)
                source.color.hdr.scene_max[channel]=scene_index?600:2000;
            source.color.hdr.scene_avg=scene_index?20:250;
            const struct pl_frame immutable=source;
            uploads=0;
            assert(dvbridge_render_curve(r,&c,&id,&source,geo,output,false,false,16));
            assert(uploads==1 && !memcmp(&source,&immutable,sizeof(source)));
            const struct dvbridge_hdr10_policy_output *state=dvbridge_render_policy_output(r);
            assert(state && !state->container.hdr.scene_avg && !state->hdr10.max_cll && !state->hdr10.max_fall);
            float pixel[4];reference_read(gpu,output,0,0,1,1,pixel);
            if (scene_index) assert(fabsf(pixel[0]-previous)>1e-3f);
            previous=pixel[0];
        }
    }
    /* Only presentation time determines the slope, even across skipped picture IDs. */
    struct dvbridge_identity timed={2,77,9};
    const struct dvbridge_curve_config adaptive={.revision=9,.source_hdr=true,.output_hdr10=true,
        .profile_id=1,.profile_revision=1,.target_nits=10000,.sdr_white_nits=203,
        .hdr_mapping={.mode=PL_CB1_BASE_DYNAMIC_ADAPTIVE_HDR,.target_peak=2000,
            .dynamic={.strength=1,.fallback_peak=1000,.adaptation_speed=1}}};
    source.color.hdr.max_luma=1000;
    assert(dvbridge_render_circuit_curve(r,&hdr10,&adaptive,&timed,&source,10,geo,output,false,false,16));
    assert(adaptive_pts==10);
    timed.picture=80;
    const double pts=10+1001./24000;
    assert(dvbridge_render_circuit_curve(r,&hdr10,&adaptive,&timed,&source,pts,geo,output,false,false,16));
    assert(adaptive_pts==pts);
    pl_tex_destroy(gpu,&input);pl_tex_destroy(gpu,&output);
}

/* Kodi's basic, bob and filter shaders fetch Y.r, U.g and V.a. Exercise
 * those exact components on the imported textures after libplacebo has drawn. */
static void check_kodi_plane_aliases(const GLuint planes[3], GLuint target, const uint8_t yuv[3])
{
    const GLenum stages[]={GL_VERTEX_SHADER,GL_FRAGMENT_SHADER};
    const char *const shaders[]={
        "#version 300 es\n"
        "void main(){gl_Position=vec4(gl_VertexID==1?3.:-1.,gl_VertexID==2?3.:-1.,0.,1.);}",
        "#version 300 es\nprecision highp float;\n"
        "uniform sampler2D yPlane,uPlane,vPlane; out vec4 pixel;"
        "void main(){pixel=vec4(texture(yPlane,vec2(.5)).r,texture(uPlane,vec2(.5)).g,"
        "texture(vPlane,vec2(.5)).a,1.);}"
    };
    GLuint program=glCreateProgram();
    GLint ok;
    for(unsigned i=0;i<2;i++) {
        GLuint shader=glCreateShader(stages[i]);
        glShaderSource(shader,1,&shaders[i],NULL);glCompileShader(shader);
        glGetShaderiv(shader,GL_COMPILE_STATUS,&ok);assert(ok);
        glAttachShader(program,shader);glDeleteShader(shader);
    }
    glLinkProgram(program);glGetProgramiv(program,GL_LINK_STATUS,&ok);assert(ok);
    glUseProgram(program);
    const char *names[]={"yPlane","uPlane","vPlane"};
    for(unsigned i=0;i<3;i++) {
        glActiveTexture(GL_TEXTURE0+i);glBindTexture(GL_TEXTURE_2D,planes[i]);
        glUniform1i(glGetUniformLocation(program,names[i]),i);
    }
    GLuint fbo;
    glGenFramebuffers(1,&fbo);glBindFramebuffer(GL_FRAMEBUFFER,fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,target,0);
    assert(glCheckFramebufferStatus(GL_FRAMEBUFFER)==GL_FRAMEBUFFER_COMPLETE);
    glViewport(0,0,1,1);glDrawArrays(GL_TRIANGLES,0,3);
    uint8_t pixel[4];glReadPixels(0,0,1,1,GL_RGBA,GL_UNSIGNED_BYTE,pixel);
    assert(glGetError()==GL_NO_ERROR && !memcmp(pixel,yuv,3));
    glBindFramebuffer(GL_FRAMEBUFFER,0);glDeleteFramebuffers(1,&fbo);
    glUseProgram(0);glDeleteProgram(program);glActiveTexture(GL_TEXTURE0);
}

static void check_native_sdr(pl_gpu gpu, struct dvbridge_renderer *r)
{
    /* Native planar R8 textures, with a ramp repeated to exercise scaling.
     * Mid-chroma and studio-range endpoints must round-trip within one code. */
    const unsigned char y[8]={16,89,162,235,16,89,162,235};
    const unsigned char uv[2]={128,128};
    GLuint ids[3]; glGenTextures(3,ids);
    struct dvbridge_gl_plane planes[3];
    glPixelStorei(GL_UNPACK_ALIGNMENT,1);
    for (int i=0; i<3; i++) {
        planes[i]=(struct dvbridge_gl_plane){ids[i],i?2:4,i?1:2};
        glBindTexture(GL_TEXTURE_2D,ids[i]);
        glTexImage2D(GL_TEXTURE_2D,0,GL_R8,planes[i].width,planes[i].height,0,GL_RED,
                     GL_UNSIGNED_BYTE,i?uv:y);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
        if (i==1) glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_SWIZZLE_G,GL_RED);
        if (i==2) glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_SWIZZLE_A,GL_RED);
    }
    struct dvbridge_gl_frame wrapped={0};
    assert(dvbridge_gl_frame_import(&wrapped,gpu,DVBRIDGE_YUV420P8,4,2,planes));
    assert(wrapped.frame.num_planes==3 && wrapped.frame.repr.bits.color_depth==8);
    wrapped.frame.repr.levels=PL_COLOR_LEVELS_LIMITED;
    wrapped.frame.color.transfer=PL_COLOR_TRC_GAMMA24;
    dvbridge_gl_frame_set_chroma(&wrapped,PL_CHROMA_LEFT);
    const struct dvbridge_identity id={2,2,1};
    const struct dvbridge_geometry same={4,2,0,0,4,2,4,2},scaled={4,2,0,0,8,4,8,4};
    struct dvbridge_curve_config c={.revision=1,.target_nits=100,.sdr_white_nits=203};
    pl_fmt fmt=pl_find_named_fmt(gpu,"rgba8");assert(fmt);
    pl_tex output=pl_tex_create(gpu,pl_tex_params(.w=4,.h=2,.format=fmt,.renderable=true,.host_readable=true));
    pl_tex enlarged=reference_texture(gpu,8,4,NULL);
    assert(output);
    for (int sd=0; sd<2; sd++) {
        wrapped.frame.repr.sys=sd?PL_COLOR_SYSTEM_BT_601:PL_COLOR_SYSTEM_BT_709;
        wrapped.frame.color.primaries=sd?PL_COLOR_PRIM_BT_601_625:PL_COLOR_PRIM_BT_709;
        c.num_points=0;
        assert(dvbridge_render_curve(r,&c,&id,&wrapped.frame,same,output,false,true,8));
        unsigned char codes[32];
        assert(pl_tex_download(gpu,pl_tex_transfer_params(.tex=output,.ptr=codes)));
        for (int i=0; i<8; i++) for (int j=0; j<3; j++) assert(abs(codes[4*i+j]-y[i])<=1);
        passes=0;
        assert(dvbridge_render_curve(r,&c,&id,&wrapped.frame,scaled,enlarged,false,false,16));
        unsigned baseline=passes;
        c.num_points=3;
        c.points[1]=(struct dvbridge_curve_point){40,10};
        c.points[2]=(struct dvbridge_curve_point){100,100};
        passes=0;
        assert(dvbridge_render_curve(r,&c,&id,&wrapped.frame,scaled,enlarged,false,false,16));
        assert(passes==baseline);
        float row[8][4];reference_read(gpu,enlarged,0,1,8,1,&row[0][0]);
        for(int i=1; i<8; i++) assert(row[i][0]>=row[i-1][0] && fabsf(row[i][0]-row[i][2])<.003f);
    }
    wrapped.frame.repr.sys=PL_COLOR_SYSTEM_BT_2020_NC;
    wrapped.frame.color=pl_color_space_hdr10;
    wrapped.frame.color.hdr.max_luma=1000;
    const struct dvbridge_policy base={.revision=1,.mode=DVBRIDGE_MODE_SDR,
        .sdr={.preset=DVBRIDGE_SDR_REFERENCE}};
    assert(dvbridge_render_sdr_policy_direct_eligible(r,&base,&id,&wrapped.frame,NULL,0,0,0,same,output,8));
    uint8_t neutral[32], default_curve[32], adjusted[32];
    assert(dvbridge_render_hdr10_policy_direct(r,&base,&id,&wrapped.frame,NULL,0,0,0,same,output,false,false,8));
    assert(pl_tex_download(gpu,pl_tex_transfer_params(.tex=output,.ptr=neutral)));
    c.source_hdr=true;
    c.num_points=0;
    assert(dvbridge_render_circuit_curve(r,&base,&c,&id,&wrapped.frame,0,same,output,false,false,8));
    assert(pl_tex_download(gpu,pl_tex_transfer_params(.tex=output,.ptr=default_curve)));
    assert(!memcmp(neutral,default_curve,sizeof(neutral)));
    c.revision=2;
    c.num_points=3;
    c.points[1]=(struct dvbridge_curve_point){500,5};
    c.points[2]=(struct dvbridge_curve_point){10000,100};
    const struct dvbridge_identity edited={id.stream,id.picture,2};
    assert(dvbridge_render_circuit_curve(r,&base,&c,&edited,&wrapped.frame,0,same,output,false,false,8));
    assert(pl_tex_download(gpu,pl_tex_transfer_params(.tex=output,.ptr=adjusted)));
    assert(adjusted[4]<neutral[4]);
    assert(!dvbridge_render_policy_commit(r,&id,output));
    assert(dvbridge_render_policy_commit(r,&edited,output));
    /* Unequal chroma makes swaps and missing channels observable. Full RGB
     * after studio-range BT.709 decoding follows the matrix below. */
    const uint8_t yuv[]={126,96,164};
    for(int i=0;i<3;i++) {
        uint8_t plane[8];memset(plane,yuv[i],sizeof(plane));
        glBindTexture(GL_TEXTURE_2D,ids[i]);
        glTexSubImage2D(GL_TEXTURE_2D,0,0,0,planes[i].width,planes[i].height,
                        GL_RED,GL_UNSIGNED_BYTE,plane);
    }
    wrapped.frame.repr.sys=PL_COLOR_SYSTEM_BT_709;
    wrapped.frame.color.primaries=PL_COLOR_PRIM_BT_709;
    wrapped.frame.color.transfer=PL_COLOR_TRC_GAMMA24;
    wrapped.frame.color.hdr=(struct pl_hdr_metadata){0};
    c.source_hdr=false;
    c.revision=1;
    c.num_points=0;
    assert(dvbridge_render_curve(r,&c,&id,&wrapped.frame,same,output,false,false,8));
    uint8_t rgb[32];
    assert(pl_tex_download(gpu,pl_tex_transfer_params(.tex=output,.ptr=rgb)));
    double luma=(yuv[0]-16)/219.,u=(yuv[1]-128)/224.,v=(yuv[2]-128)/224.;
    double red=luma+2*(1-.2126)*v,blue=luma+2*(1-.0722)*u;
    const double expected[]={red,(luma-.2126*red-.0722*blue)/.7152,blue};
    for(int i=0;i<8;i++) for(int ch=0;ch<3;ch++)
        assert(abs(rgb[4*i+ch]-(int)lround(255*expected[ch]))<=1);
    check_kodi_plane_aliases(ids,pl_opengl_unwrap(gpu,output,NULL,NULL,NULL),yuv);
    fprintf(stderr,"R8 YUV420P8 aliases: native YUV %u/%u/%u; BT.709 RGB %u/%u/%u\n",
            yuv[0],yuv[1],yuv[2],rgb[0],rgb[1],rgb[2]);
    pl_tex_destroy(gpu,&output);pl_tex_destroy(gpu,&enlarged);
    dvbridge_gl_frame_release(&wrapped);glDeleteTextures(3,ids);
}

static void check_output_codes(pl_gpu gpu, struct dvbridge_renderer *r)
{
    enum { W=64 };
    float samples[W][4];
    float mid=powf(.5f,1/2.4f);
    for (int i=0;i<W;i++)
        memcpy(samples[i],(float[4]){mid,mid,mid,1},sizeof(samples[i]));
    pl_tex input=reference_texture(gpu,W,1,&samples[0][0]);
    struct pl_frame src=reference_frame(input,W,1);
    src.repr=pl_color_repr_rgb;
    src.repr.alpha=PL_ALPHA_NONE;
    src.color=(struct pl_color_space){.primaries=PL_COLOR_PRIM_BT_709,.transfer=PL_COLOR_TRC_GAMMA24};
    const struct dvbridge_identity id={5,1,4};
    const struct dvbridge_geometry g={W,1,0,0,W,1,W,1};
    const unsigned depths[]={8,10,12};
    for(unsigned n=0;n<3;n++) for(unsigned limited=0;limited<2;limited++) {
        unsigned bits=depths[n],max=(1u<<bits)-1,offset=limited?16u<<(bits-8):0;
        unsigned span=limited?219u<<(bits-8):max;
        float peak=n?1000:200;
        struct dvbridge_curve_config c={.revision=4,.sdr_white_nits=203,.num_points=3,
            .output_hdr10=n!=0,.target_nits=peak,.sdr_gamma=2.3f,
            .points={{0,0},{50,20},{100,peak}}};
        double signal=n?pq_code(20):pow(.1,1/2.3);
        double expected=offset+span*signal;
        GLuint tex,fbo;
        glGenTextures(1,&tex);glBindTexture(GL_TEXTURE_2D,tex);
        glTexStorage2D(GL_TEXTURE_2D,1,n==0?GL_RGBA8:n==1?GL_RGB10_A2:0x805B,W,1);
        glGenFramebuffers(1,&fbo);glBindFramebuffer(GL_FRAMEBUFFER,fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,tex,0);
        assert(glCheckFramebufferStatus(GL_FRAMEBUFFER)==GL_FRAMEBUFFER_COMPLETE);
        pl_tex target=pl_opengl_wrap(gpu,pl_opengl_wrap_params(.framebuffer=fbo,.width=W,.height=1));
        assert(target && target->params.format->component_depth[0]>=(int)bits);
        assert(dvbridge_render_curve(r,&c,&id,&src,g,target,false,limited,bits));
        glBindFramebuffer(GL_FRAMEBUFFER,fbo);
        union {unsigned char u8[4*W];uint16_t u16[4*W];uint32_t packed[W];} codes;
        GLint type,format;glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_TYPE,&type);
        glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_FORMAT,&format);assert(format==GL_RGBA);
        glReadPixels(0,0,W,1,format,type,&codes);assert(glGetError()==GL_NO_ERROR);
        double sum=0;
        for(int i=0;i<W;i++) {
            int code;
            if(type==GL_UNSIGNED_BYTE) code=codes.u8[4*i];
            else if(type==GL_UNSIGNED_INT_2_10_10_10_REV) code=codes.packed[i]&1023;
            else {assert(type==GL_UNSIGNED_SHORT);code=lround(codes.u16[4*i]*max/65535.);}
            assert(abs(code-(int)lround(expected))<=1);
            sum+=code;
        }
        assert(fabs(sum/W-expected)<1);
        pl_tex_destroy(gpu,&target);glBindFramebuffer(GL_FRAMEBUFFER,0);
        glDeleteFramebuffers(1,&fbo);glDeleteTextures(1,&tex);
    }
    pl_tex_destroy(gpu,&input);
}

static void check_mastered_highlights(pl_gpu gpu, struct dvbridge_renderer *r)
{
    const float inputs[]={1000,2000,4000};
    float ramp[3][4];
    for (unsigned i=0;i<3;i++) {
        const float pq=pq_code(inputs[i]);
        memcpy(ramp[i],(float[4]){pq,pq,pq,1},sizeof(ramp[i]));
    }
    const struct dvbridge_geometry geo={3,1,0,0,3,1,3,1};
    pl_tex in=reference_texture(gpu,3,1,&ramp[0][0]);
    pl_tex out=reference_texture(gpu,3,1,NULL);
    struct pl_frame source=reference_frame(in,3,1);
    source.repr=pl_color_repr_rgb;
    source.repr.alpha=PL_ALPHA_NONE;
    source.color=(struct pl_color_space){.primaries=PL_COLOR_PRIM_BT_2020,
        .transfer=PL_COLOR_TRC_PQ,.hdr={.max_luma=4000,.max_cll=1000}};
    struct dvbridge_identity id={28,1,99};
    const enum pl_cb1_base_mode modes[]={PL_CB1_BASE_BT2446A,
        PL_CB1_BASE_SDR_REFERENCE,PL_CB1_BASE_ST2094_10};
    for (unsigned m=0;m<sizeof(modes)/sizeof(modes[0]);m++) {
        struct dvbridge_curve_config curve={.revision=id.revision,.source_hdr=true,
            .target_nits=100,.sdr_white_nits=100,.sdr_gamma=2.4f,
            .gamut=DVBRIDGE_GAMUT_BT709,.conversion_preset=true,
            .hdr_mapping={.mode=modes[m],.source_peak=4000,.target_peak=100}};
        const struct dvbridge_policy sdr={.revision=id.revision,.mode=DVBRIDGE_MODE_SDR,
            .sdr={.preset=DVBRIDGE_SDR_REFERENCE,.gamut=DVBRIDGE_GAMUT_BT709}};
        assert(dvbridge_render_sdr_policy_rgb(r,&sdr,&id,&source,NULL,0,0,0,geo));
        assert(dvbridge_render_sdr_policy_resolve_curve(r,out,false,false,16,&curve));
        float pixel[3][4], values[3];
        reference_read(gpu,out,0,0,3,1,&pixel[0][0]);
        for(unsigned i=0;i<3;i++) {
            values[i]=100*powf(pixel[i][0],2.4f);
            const float expected=pl_cb1_hdr_mapping_sample(curve.hdr_mapping,inputs[i]);
            assert(fabsf(values[i]-expected)<.5f);
        }
        assert(values[0]<values[1] && values[1]<values[2] && values[2]<=100.05f);
        printf("Mastered HDR-to-SDR base %u: %.2f / %.2f / %.2f nits\n",
               modes[m],values[0],values[1],values[2]);
        id.picture++;
    }
    pl_tex_destroy(gpu,&out);
    pl_tex_destroy(gpu,&in);
}

static void check_packed_sdr_expansion(pl_gpu gpu,struct dvbridge_renderer *r)
{
    float pixels[8][8][4];
    for (int y=0;y<8;y++) for (int x=0;x<8;x++)
        for (int k=0;k<4;k++) pixels[y][x][k]=k==3 ? 1 : y<4 ? 0 : 1;
    pl_tex input=reference_texture(gpu,8,8,&pixels[0][0][0]);
    pl_tex carrier=pl_tex_create(gpu,pl_tex_params(.w=8,.h=8,.renderable=true,
        .format=pl_find_fmt(gpu,PL_FMT_UNORM,4,8,8,PL_FMT_CAP_RENDERABLE)));
    struct pl_frame src=reference_frame(input,8,8);
    src.repr=pl_color_repr_rgb;
    src.repr.alpha=PL_ALPHA_NONE;
    src.color=(struct pl_color_space){.primaries=PL_COLOR_PRIM_BT_709,.transfer=PL_COLOR_TRC_GAMMA24};
    const struct dvbridge_geometry geo={8,8,0,0,8,8,8,8};
    struct dvbridge_identity id={5,1,4};
    const struct dvbridge_policy policy={.mode=DVBRIDGE_MODE_HDR10_EXPERT,
        .tv={.peak_nits=1000,.gamut=DVBRIDGE_GAMUT_BT2020}};
    struct dvbridge_curve_config c={.revision=4,.sdr_white_nits=203,.num_points=3,
        .output_hdr10=true,.target_nits=1000,.points={{0,0},{50,20},{100,1000}}};
    assert(!dvbridge_render_sdr_hdr10_422_prepare(r,&policy,&c,&id,&src,0,geo,8));
    for (unsigned bits=10;bits<=12;bits+=2) {
        id.picture++;
        assert(dvbridge_render_sdr_hdr10_422_prepare(r,&policy,&c,&id,&src,0,geo,bits));
        assert(!dvbridge_render_policy_commit(r,&id,carrier));
        assert(!dvbridge_render_hdr10_policy_pack422_depth(r,carrier,22-bits));
        assert(dvbridge_render_hdr10_policy_pack422_depth(r,carrier,bits));
        assert(dvbridge_render_policy_commit(r,&id,carrier));
        GLuint fbo=0;
        pl_opengl_unwrap(gpu,carrier,NULL,NULL,&fbo);
        assert(fbo);
        uint8_t bytes[8][32];
        glBindFramebuffer(GL_FRAMEBUFFER,fbo);
        glReadPixels(0,0,8,8,GL_RGBA,GL_UNSIGNED_BYTE,bytes);
        glBindFramebuffer(GL_FRAMEBUFFER,0);
        assert(glGetError()==GL_NO_ERROR);
        const int step=1<<(12-bits);
        for (int y=0;y<8;y++) for (int x=0;x<8;x++) {
            const int luma=16*bytes[y][4*x+1]+(bytes[y][4*x+2]&15);
            assert(luma%step==0);
            assert(abs(luma-256-(y<4 ? lround(pq_code(1000)*3504/step)*step : 0))<=step);
        }
    }
    pl_tex_destroy(gpu,&input);
    pl_tex_destroy(gpu,&carrier);
}

int main(void)
{
    check_config();
    struct reference_gpu g=reference_gpu_create();
    struct dvbridge_renderer *r=dvbridge_renderer_create(g.gl->gpu);
    assert(r);
    check_packed_sdr_expansion(g.gl->gpu,r);
    check_mastered_highlights(g.gl->gpu,r);
    for (unsigned hdr=0; hdr<2; hdr++) for(unsigned out=0; out<2; out++) {
        struct dvbridge_curve_config c={.revision=7,.source_hdr=hdr,.output_hdr10=out,
            .target_nits=out?1000:100,.sdr_white_nits=203};
        const float signal=hdr?pq_code(50):powf(.5f,1/2.4f);
        const float samples[][4]={{0,0,0,1},{signal,signal,signal,1},{signal,0,0,1}};
        pl_tex input=reference_texture(g.gl->gpu,3,1,&samples[0][0]);
        pl_tex output=reference_texture(g.gl->gpu,3,1,NULL);
        struct pl_frame source=reference_frame(input,3,1);
        source.color=(struct pl_color_space){.primaries=hdr?PL_COLOR_PRIM_BT_2020:PL_COLOR_PRIM_BT_709,
            .transfer=hdr?PL_COLOR_TRC_PQ:PL_COLOR_TRC_GAMMA24,.hdr={.max_luma=hdr?10000:100}};
        source.repr=pl_color_repr_rgb; source.repr.alpha=PL_ALPHA_NONE;
        const struct dvbridge_geometry geo={3,1,0,0,3,1,3,1};
        const struct dvbridge_identity id={1,1,7};
        float pixels[3][4],native[3][4];
        passes=0;
        assert(dvbridge_render_curve(r,&c,&id,&source,geo,output,false,false,16));
        reference_read(g.gl->gpu,output,0,0,3,1,&native[0][0]);
        unsigned baseline_passes=passes;
        uploads=passes=readbacks=0;
        c.num_points=3;
        c.points[1]=(struct dvbridge_curve_point){50,10};
        c.points[2]=(struct dvbridge_curve_point){hdr?10000:100,c.target_nits};
        assert(dvbridge_render_curve(r,&c,&id,&source,geo,output,false,false,16));
        reference_read(g.gl->gpu,output,0,0,3,1,&pixels[0][0]);
        assert(pixels[0][0]<.001f && pixels[1][0]<native[1][0] && pixels[2][0]>pixels[2][2]);
        float expected=out?pq_code(10):powf(.1f,1/2.4f);
        fprintf(stderr,"route %u/%u expected %f got %f baseline %f\n",hdr,out,expected,pixels[1][0],native[1][0]);
        assert(fabsf(pixels[1][0]-expected)<1.f/1023);
        double nits=out?pq_nits(pixels[1][0]):100*pow(pixels[1][0],2.4);
        assert(fabs(nits-10)/c.target_nits<1e-5);
        assert(passes==baseline_passes && uploads==1 && !readbacks);
        uploads=passes=0;
        assert(dvbridge_render_curve(r,&c,&id,&source,geo,output,false,false,16));
        assert(!uploads && !readbacks && passes==baseline_passes);
        struct dvbridge_curve_config close=c;
        close.num_points=4;
        close.points[3]=c.points[2];
        close.points[2]=(struct dvbridge_curve_point){50.001f,10.1f};
        assert(!dvbridge_render_curve(r,&close,&id,&source,geo,output,false,false,16));
        c.points[1].output_nits=11;
        assert(dvbridge_render_curve(r,&c,&id,&source,geo,output,false,false,16));
        assert(uploads==1);
        if (hdr) {
            // Adjacent FP32 inputs can land on the same PQ reference sample.
            c.points[1].source_nits=nextafterf(10000,0);
            assert(!dvbridge_render_curve(r,&c,&id,&source,geo,output,false,false,16));
            assert(!dvbridge_render_policy_output(r));
            c.points[1].source_nits=50;
            assert(dvbridge_render_curve(r,&c,&id,&source,geo,output,false,false,16));
        }
        assert(dvbridge_render_policy_commit(r,&id,output));
        assert(!dvbridge_render_curve(r,&c,&id,&source,geo,input,false,false,16));
        if(out) assert(!dvbridge_render_curve(r,&c,&id,&source,geo,output,false,false,8));
        pl_tex_destroy(g.gl->gpu,&output);pl_tex_destroy(g.gl->gpu,&input);
    }
    check_editor_hdr_preview(g.gl->gpu,r);
    check_hdr_variants(g.gl->gpu,r);
    check_native_sdr(g.gl->gpu,r);
    check_output_codes(g.gl->gpu,r);
    dvbridge_renderer_destroy(r);reference_gpu_destroy(&g);
}
