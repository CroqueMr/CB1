/* SPDX-License-Identifier: MIT */
#pragma once

#include <math.h>

/* Independent PQ reference for zero display black. Evaluate cubic Bezier
 * control points directly, without using the renderer or its LUT builder. */
static inline double reference_cm4(double x,double peak,double target,double avg,double floor)
{
    const double s=fmax(peak,avg);
    if(x>=s)return target;
    const double k=fmin(.1,target/2),v=fmax(0,avg-k)/(s-k);
    const double gap=s-target+k;
    const double ratio=fmin(target/s,2-sqrt(3));
    const double pivot=fmin(avg,fmin(target-ratio*(s-avg),
        fmax(avg-gap*v*v*(1+gap*(1-v)/(s-k)),fmax(avg-s+target,ratio*avg))));
    const double start=fmin(floor,avg-pivot);
    if(x<=start)return 0;
    const double slope=fmin(1-avg+pivot,pow((ratio+sqrt(3*ratio*(4-ratio)))/2,2));
    const double x0=x<avg?start:avg,x1=x<avg?avg:s;
    const double y0=x<avg?0:pivot,y1=x<avg?pivot:target;
    const double len=x1-x0,tail=(y1-y0)*(y1-y0)/len;
    const double a=y0+(x<avg?tail:slope*len)/3,b=y1-(x<avg?slope*len:tail)/3;
    const double t=(x-x0)/len,u=1-t;
    return u*u*u*y0+3*t*u*(u*a+t*b)+t*t*t*y1;
}

static inline double v6_mean(int word)
{
    return fmin(1,fmax(0,2290./4095+(word-2048)/2048.));
}
