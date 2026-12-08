#include <assert.h>
#include "display_scale.h"
int main(void){
 for(int f=0;f<FILTER_COUNT;f++) for(int max=0;max<2;max++) {
  int limit=max?375:320;
  for(int scale=1;scale<=8;scale*=2){
   int w=scale_width(limit,scale,f);
   assert(w<=limit && w>0);
   int step=(f==FILTER_AUTO||f==FILTER_INTEGER)&&w>=400/scale&&w%(400/scale)==0?scale:1;
   int src=400/step;
   for(int x=0;x<w;x++){
    ScaleSample a=scale_axis(x,src,w,f);
    assert(a.pixel<src && a.weight<=256);
    assert(scale_ink(0,0,0,0,a,a)==0);
    assert(scale_ink(1,1,1,1,a,a)==255);
   }
  }
 }
 assert(scale_width(375,1,FILTER_AREA)==375);
 assert(scale_width(375,1,FILTER_INTEGER)==200);
 assert(scale_width(375,4,FILTER_AUTO)==300);
 return 0;
}
