/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <time.h>
#include "reference_test.h"
static unsigned program_creations;
static bool fail_program_creation;
static GLuint counted_program(void)
{
    program_creations++;
    return fail_program_creation?0:glCreateProgram();
}
#define glCreateProgram counted_program
#include "../src/dvbridge_render.c"
#undef glCreateProgram

/* A stale specialization silently selects a different analysis or transport. */
static void check_program(struct dvbridge_renderer *r,bool lookup,const char *prefix,
                          unsigned lanes)
{
    assert(dve_program(r,lookup));
    GLint linked,size[3];
    glGetProgramiv(r->enhanced_program,GL_LINK_STATUS,&linked);
    glGetProgramiv(r->enhanced_program,GL_COMPUTE_WORK_GROUP_SIZE,size);
    assert(linked && size[0]==(int)lanes && size[1]==1 && size[2]==1);
    GLuint shader;GLsizei count;
    glGetAttachedShaders(r->enhanced_program,1,&count,&shader);assert(count==1);
    GLint length;glGetShaderiv(shader,GL_SHADER_SOURCE_LENGTH,&length);
    char *source=malloc(length);assert(source);
    glGetShaderSource(shader,length,NULL,source);
    assert(!strncmp(source,prefix,strlen(prefix)));
    /* Include the compiler's actual input in the before/after witness. */
    uint64_t hash=14695981039346656037ULL;
    for(char *p=source;*p;p++){hash^=(unsigned char)*p;hash*=1099511628211ULL;}
    printf("shader %016llx\n",(unsigned long long)hash);
    free(source);
    GLuint cached=r->enhanced_program;
    assert(dve_program(r,lookup) && r->enhanced_program==cached);
    assert(glGetError()==GL_NO_ERROR);
}

static void check_scratch(struct dvbridge_renderer *r,bool authored,bool analytic,
                          unsigned width,unsigned height,GLint expected)
{
    r->enhanced_authored=authored;
    assert(dve_allocate(r,width,height,false,analytic,-1));
    for(unsigned i=0;i<2;i++){
        GLint bytes=0;
        glBindBuffer(GL_SHADER_STORAGE_BUFFER,r->dv.buffers[i]);
        glGetBufferParameteriv(GL_SHADER_STORAGE_BUFFER,GL_BUFFER_SIZE,&bytes);
        assert(bytes==expected);
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER,0);
    dv_release(r);
    assert(glGetError()==GL_NO_ERROR);
}

int main(int argc,char **argv)
{
    struct reference_gpu g=reference_gpu_create();
    struct dvbridge_renderer *r=dvbridge_renderer_create(g.gl->gpu);assert(r);
    bool benchmark=argc==2 && !strcmp(argv[1],"--bench");
    r->enhanced_authored=r->enhanced_authored_curve=true;
    r->enhanced_linear=r->enhanced_prepack=true;
    assert(dve_program(r,false));
    GLuint full=r->enhanced_program;
    r->enhanced_skip_aux=true;
    assert(dve_program(r,false));
    GLuint reduced=r->enhanced_program;
    program_creations=0;
    struct timespec start,end;
    clock_gettime(CLOCK_MONOTONIC,&start);
    for(unsigned i=0;i<60;i++){
        r->enhanced_skip_aux=i%2;
        assert(dve_program(r,false) && r->dv.program==r->enhanced_program);
    }
    clock_gettime(CLOCK_MONOTONIC,&end);
    printf("Adaptive: %u program creations for 60 switches in %.3f ms\n",program_creations,
        (end.tv_sec-start.tv_sec)*1e3+(end.tv_nsec-start.tv_nsec)/1e6);
    if(benchmark){
        dvbridge_renderer_destroy(r);
        reference_gpu_destroy(&g);
        return 0;
    }
    assert(program_creations==0 && full!=reduced && glIsProgram(full) && glIsProgram(reduced));
    fail_program_creation=true;
    assert(!dve_program(r,true));
    fail_program_creation=false;
    assert(glIsProgram(full) && glIsProgram(reduced));
    assert(r->enhanced_program==reduced && r->dv.program==reduced && !r->enhanced_pq_lookup);
    assert(dve_program(r,true) && r->enhanced_pq_lookup);
    GLuint lookup=r->enhanced_program;
    assert(!glIsProgram(full) && glIsProgram(reduced));
    assert(dve_program(r,false) && !r->enhanced_pq_lookup && r->enhanced_program==reduced);
    dvbridge_renderer_destroy(r);
    assert(!glIsProgram(reduced) && !glIsProgram(lookup));
    r=dvbridge_renderer_create(g.gl->gpu);assert(r);

    const char *base="#version 310 es\nprecision highp float;";
    check_program(r,false,base,128);
    check_program(r,true,"#version 310 es\n#define CB1_DVE_PQ_LOOKUP 1\nprecision",128);
    check_program(r,false,base,128);
    struct {bool *value;const char *prefix;unsigned lanes;} cases[]={
        {&r->enhanced_analytic_pq,"#define CB1_DVE_ANALYTIC_PQ 1\n",64},
        {&r->enhanced_linear,"#define CB1_DVE_LINEAR_INPUT 1\n",128},
        {&r->enhanced_prepack,"#define CB1_DVE_PREPACK 1\n",128},
        {&r->ai_enhanced_fused,"#define CB1_DVE_STATS_ONLY 1\n",128},
        {&r->ai_enhanced_prepack,"#define CB1_DVE_STATS_ONLY 1\n#define CB1_DVE_QUAD_STATS 1\n",128},
        {&r->enhanced_authored,"#define CB1_DVE_AUTHORED 1\n",128},
        {&r->enhanced_skip_aux,"#define CB1_DVE_SKIP_AUX 1\n",128},
        {&r->enhanced_authored_curve,"#define CB1_DVE_AUTHORED_CURVE 1\n",128},
    };
    for(unsigned i=0;i<sizeof(cases)/sizeof(*cases);i++){
        char prefix[160];snprintf(prefix,sizeof(prefix),"#version 310 es\n%sprecision",cases[i].prefix);
        if(cases[i].value==&r->ai_enhanced_prepack)r->ai_enhanced_fused=true;
        *cases[i].value=true;check_program(r,false,prefix,cases[i].lanes);
        if(cases[i].value==&r->ai_enhanced_prepack)r->ai_enhanced_fused=false;
        *cases[i].value=false;check_program(r,false,base,128);
    }
    check_scratch(r,false,false,3840,2160,129600);
    check_scratch(r,true,false,3840,2160,259200);
    check_scratch(r,true,true,3840,2160,518400);
    check_scratch(r,true,true,1921,801,96192);
    r->target_width=3840;r->target_height=2160;
    check_scratch(r,true,true,1921,801,96192);
    r->target_width=4096;
    check_scratch(r,true,true,3840,2160,1036800);
    dvbridge_renderer_destroy(r);reference_gpu_destroy(&g);
    puts("PASS shader specialization transitions and cache reuse");
}
