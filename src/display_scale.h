#pragma once
/* 400x240 monochrome framebuffer, 1 = ink. Axis weights sum to 256. */
enum { FILTER_AREA, FILTER_AUTO, FILTER_INTEGER, FILTER_SHARP, FILTER_NEAREST, FILTER_COUNT };
typedef struct { unsigned short pixel, weight; } ScaleSample;
static inline ScaleSample scale_axis(int i, int src, int dst, int filter)
{
    int p, w;
    if (filter == FILTER_NEAREST || dst >= src) {
        p = i * src / dst;
        w = 256;
    } else if (filter == FILTER_AREA || filter == FILTER_AUTO || filter == FILTER_INTEGER) {
        p = i * src / dst;
        w = ((p + 1) * dst - i * src) * 256 / src;
    } else {
        int n = (2*i+1)*src-dst, d=2*dst;
        p=n/d;
        w=256-(n%d)*256/d;
        /* Sharpen the interpolation around its midpoint. */
        w=128+(w-128)*3/2;
        if(w<0) w=0;
        if(w>256) w=256;
    }
    if(p>=src-1) { p=src-1; w=256; }
    return (ScaleSample){p,w};
}
static inline unsigned scale_ink(unsigned a,unsigned b,unsigned c,unsigned d,ScaleSample x,ScaleSample y)
{
    unsigned u=a*x.weight+b*(256-x.weight);
    unsigned v=c*x.weight+d*(256-x.weight);
    return (u*y.weight+v*(256-y.weight)+128)/257;
}
/* Integer mode fits the game's true pixel grid; native full-size games
 * require 2:1 reduction. Auto instead retains full selected size. */
static inline int scale_width(int limit,int logical_scale,int filter)
{
    int source=400/logical_scale;
    if(filter==FILTER_AUTO || filter==FILTER_INTEGER) {
        if(source<=limit) return source*(limit/source);
        if(filter==FILTER_INTEGER) return 200;
    }
    return limit;
}
