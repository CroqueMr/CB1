/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef CB1_L8_PRECISION_GLSL_H
#define CB1_L8_PRECISION_GLSL_H

#define CB1_L8_PRECISION_GLSL \
"#if defined(CB1_L8_CW) && (__VERSION__ >= 400 || (defined(GL_ES) && __VERSION__ >= 320))\n" \
"#define CB1_L8_COMPENSATED\n" \
"// A pair of floats carries the rounding error. Keep these operations ordered.\n" \
"struct L8 { vec3 h, l; };\n" \
"L8 l8v(vec3 a) { return L8(a, vec3(0)); }\n" \
"L8 l8s(float a) { return l8v(vec3(a)); }\n" \
"L8 l8sum(vec3 a, vec3 b) {\n" \
"    precise vec3 h = a+b, t = h-a, l = (a-(h-t))+(b-t);\n" \
"    return L8(h,l);\n" \
"}\n" \
"L8 l8norm(vec3 a, vec3 b) {\n" \
"    precise vec3 h = a+b, l = (a-h)+b;\n" \
"    return L8(h,l);\n" \
"}\n" \
"L8 l8add(L8 a, L8 b) {\n" \
"    L8 s = l8sum(a.h,b.h);\n" \
"    return l8norm(s.h,s.l+(a.l+b.l));\n" \
"}\n" \
"L8 l8sub(L8 a, L8 b) { return l8add(a,L8(-b.h,-b.l)); }\n" \
"// Split at 12 mantissa bits. A GLSL multiply-add need not be fused.\n" \
"vec3 l8error(vec3 a,vec3 b,vec3 ab) {\n" \
"    vec3 ah=uintBitsToFloat((floatBitsToUint(a)+2048u)&0xfffff000u);\n" \
"    vec3 bh=uintBitsToFloat((floatBitsToUint(b)+2048u)&0xfffff000u);\n" \
"    precise vec3 al=a-ah, bl=b-bh;\n" \
"    precise vec3 e=(((ah*bh-ab)+ah*bl)+al*bh)+al*bl;\n" \
"    return e;\n" \
"}\n" \
"L8 l8mul(L8 a, L8 b) {\n" \
"    precise vec3 h = a.h*b.h;\n" \
"    precise vec3 l = l8error(a.h,b.h,h)+(a.h*b.l+a.l*b.h);\n" \
"    return l8norm(h,l);\n" \
"}\n" \
"L8 l8scale(L8 a, float b) { return l8mul(a,l8s(b)); }\n" \
"L8 l8div(L8 a, L8 b) {\n" \
"    precise vec3 q = a.h/b.h;\n" \
"    precise vec3 p=q*b.h;\n" \
"    precise vec3 l = ((a.h-p-l8error(q,b.h,p))+(a.l-q*b.l))/b.h;\n" \
"    return l8norm(q,l);\n" \
"}\n" \
"L8 l8lane(L8 a, int j) { return L8(vec3(a.h[j]),vec3(a.l[j])); }\n" \
"L8 l8matrix(mat3 m, L8 a) {\n" \
"    return l8add(l8mul(l8v(m[0]),l8lane(a,0)),\n" \
"           l8add(l8mul(l8v(m[1]),l8lane(a,1)),l8mul(l8v(m[2]),l8lane(a,2))));\n" \
"}\n" \
"// Piecewise PQ in a local coordinate [-0.5, 0.5]. Carry the residual\n" \
"// of the leading terms through the multiply-adds.\n" \
"L8 l8poly(L8 x, ivec3 idx) {\n" \
"    ivec3 a = 4*idx;\n" \
"    vec4 r=cm4_pq_table[a.r+3], g=cm4_pq_table[a.g+3], b=cm4_pq_table[a.b+3];\n" \
"    vec3 v = vec3(r.w,g.w,b.w)*x.h+vec3(r.z,g.z,b.z);\n" \
"    v = (v*x.h+vec3(r.y,g.y,b.y))*x.h+vec3(r.x,g.x,b.x);\n" \
"    r=cm4_pq_table[a.r+2]; g=cm4_pq_table[a.g+2]; b=cm4_pq_table[a.b+2];\n" \
"    v = (v*x.h+vec3(r.w,g.w,b.w))*x.h+vec3(r.z,g.z,b.z);\n" \
"    v = (v*x.h+vec3(r.y,g.y,b.y))*x.h+vec3(r.x,g.x,b.x);\n" \
"    L8 y=l8v(v);\n" \
"    for(int i=1;i>=0;--i) {\n" \
"        r=cm4_pq_table[a.r+i]; g=cm4_pq_table[a.g+i]; b=cm4_pq_table[a.b+i];\n" \
"        y=l8add(L8(vec3(r.z,g.z,b.z),vec3(r.w,g.w,b.w)),l8mul(y,x));\n" \
"        y=l8add(L8(vec3(r.x,g.x,b.x),vec3(r.y,g.y,b.y)),l8mul(y,x));\n" \
"    }\n" \
"    return y;\n" \
"}\n" \
"L8 l8pq(L8 n) {\n" \
"    ivec3 e;\n" \
"    vec3 m=frexp(clamp(n.h,vec3(0.000003814697265625),vec3(10000.)),e);\n" \
"    vec3 k=ldexp(vec3(1),ivec3(1)-e);\n" \
"    L8 y=l8poly(L8(2.*m-1.5,n.l*k),e+17);\n" \
"    bvec3 tiny=lessThan(n.h,vec3(0.000003814697265625));\n" \
"    if(any(tiny)) {\n" \
"        y.h=mix(y.h,cb1_cm4_pq(n.h),tiny);\n" \
"        y.l=mix(y.l,vec3(0.),tiny);\n" \
"    }\n" \
"    return y;\n" \
"}\n" \
"L8 l8linear(L8 q) {\n" \
"    vec3 bounded=clamp(q.h,0.,1.), x=bounded*16.;\n" \
"    ivec3 i=min(ivec3(x),ivec3(15));\n" \
"    vec3 l=mix(vec3(0),q.l,equal(q.h,bounded));\n" \
"    L8 n=l8poly(L8(x-(vec3(i)+.5),16.*l),32+i);\n" \
"    n.h=max(n.h,vec3(0.));\n" \
"    return n;\n" \
"}\n" \
"L8 l8decode(L8 q, L8 I, L8 gain, L8 t, L8 n, L8 rgb) {\n" \
"    bool sg = gain.h.x!=1. || gain.l.x!=0.;\n" \
"    L8 k = l8mul(gain,l8add(l8s(1.),l8scale(t,3.)));\n" \
"    L8 d = l8sub(k,l8s(1.));\n" \
"    L8 change = l8add(l8mul(d,l8sub(q,I)),l8mul(l8scale(t,4.),I));\n" \
"    // IPT inverse times forward minus identity, including the authored rounding.\n" \
"    vec3 err = mat3(-4.849e-7,2.0352e-6,1.033e-7,-6.7e-9,-2.4116e-6,1.135e-7,4.916e-7,3.764e-7,-2.168e-7)*q.h;\n" \
"    L8 v = l8linear(l8add(q,l8add(change,l8v(err*(sg?k.h:d.h)))));\n" \
"    return sg ? l8matrix(cm4_lms_rgb,v) : l8add(rgb,l8matrix(cm4_lms_rgb,l8sub(v,n)));\n" \
"}\n" \
"L8 l8top(L8 v) {\n" \
"    int i = v.h.r>v.h.g ? 0 : 1;\n" \
"    return l8lane(v,v.h.b>v.h[i]?2:i);\n" \
"}\n" \
"vec3 l8refine(vec3 source,vec3 adjusted,vec3 residual,float approximateRoom) {\n" \
"    L8 rgb = l8scale(l8v(source),203.);\n" \
"    #ifdef CB1_CROSS_GAMUT_TRIM\n" \
"    rgb.h = clamp(rgb.h,vec3(0.),vec3(cm4_sop.w));\n" \
"    rgb.l = mix(rgb.l,vec3(0.),notEqual(residual,vec3(0.)));\n" \
"    #endif\n" \
"    if(any(notEqual(cm4_flags.xyz,vec3(0.)))) rgb=l8v(adjusted);\n" \
"    L8 n = l8matrix(cm4_rgb_lms,rgb), q = l8pq(n);\n" \
"    L8 a = l8sub(l8lane(q,0),l8lane(q,1)), b = l8sub(l8lane(q,2),l8lane(q,1));\n" \
"    L8 I = l8add(l8lane(q,1),l8div(l8add(l8scale(a,2.),b),l8s(5.)));\n" \
"    L8 P = l8div(l8add(l8scale(a,4455.),l8scale(b,396.)),l8s(1000.));\n" \
"    L8 T = l8div(l8sub(l8scale(a,8056.),l8scale(b,11628.)),l8s(10000.));\n" \
"    L8 sq = l8add(l8mul(P,P),l8mul(T,T));\n" \
"    vec3 radius = sqrt(sq.h);\n" \
"    precise vec3 sqr = radius*radius;\n" \
"    L8 S = l8sum(radius,(sq.h-sqr-l8error(radius,radius,sqr)+sq.l)/(2.*max(radius,vec3(1e-30))));\n" \
"    L8 t = l8mul(S,L8(vec3(cm4_shape.z),vec3(cm4_tail.x)));\n" \
"    #ifdef CB1_L8_UNIT_SG\n" \
"    L8 gain=l8s(1.);\n" \
"    #else\n" \
"    L8 gain = L8(vec3(cm4_tail.y),vec3(cm4_tail.z));\n" \
"    #endif\n" \
"    if(t.h.x < -0.125) t = l8s(-0.125);\n" \
"    // Re-evaluate the highlight shoulder if the estimated headroom is close.\n" \
"    if(t.h.x>0. && t.h.x>0.45*approximateRoom) {\n" \
"        L8 boosted = rgb;\n" \
"        if(gain.h.x>1.) boosted = l8decode(q,I,gain,l8s(0.),n,rgb);\n" \
"        L8 display = rgb;\n" \
"        #ifdef CB1_CROSS_GAMUT_TRIM\n" \
"        display = l8matrix(cm4_to_display,l8add(rgb,l8v(residual)));\n" \
"        boosted = l8matrix(cm4_to_display,l8add(boosted,l8v(residual)));\n" \
"        #endif\n" \
"        L8 m = l8top(display), v = l8top(boosted);\n" \
"        L8 top = l8pq(m.h.x>v.h.x ? m : v);\n" \
"        L8 room = l8div(l8sub(L8(vec3(cm4_peak_pq.x),vec3(cm4_peak_pq.y)),top),l8scale(top,4.));\n" \
"        if(room.h.x<=0.) t = l8s(0.);\n" \
"        else if(t.h.x>room.h.x*.5) t = l8mul(room,l8sub(l8s(1.),l8div(room,l8scale(t,4.))));\n" \
"    }\n" \
"    return l8decode(q,I,gain,t,n,rgb).h;\n" \
"}\n" \
"#endif\n"

#endif
