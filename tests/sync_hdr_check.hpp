#pragma once
#include <algorithm>
#include <cmath>
#include <stdexcept>

// Independent scalar reference for the lab's B384, 1.35x, balanced Sync path.
// Fit is 358x224 within the 384x224 grid on the 2880x1800 HDR fixture.
// Check the actual captured frame and decoded grid in memory, never an image file.
inline float check_sync_hdr(const void* source,const void* guide,const void* edit,
                            const void* output,float white) {
    auto src=static_cast<const __fp16*>(source);
    auto proxy=static_cast<const __fp16*>(guide);
    auto delta=static_cast<const __fp16*>(edit);
    auto dst=static_cast<const __fp16*>(output);
    auto inv=[](float x){return x*x*(.758f+.242f*x);};
    float worst=0;
    for(int y=0;y<1800;y+=17) for(int x=0;x<2880;x+=19) {
        int p=4*(y*2880+x);
        float native[3],sum[3]{},best=0,total=0,peak=0;
        for(int c=0;c<3;c++) {
            float v=std::max(0.f,src[p+c]/white);
            peak=std::max(peak,v);
            float t=std::min(v,1-.0625f/std::max(v-.5f,.25f));
            native[c]=std::min(12.92f*t,1.138f*std::sqrt(t)-.138f*t);
        }
        float u=13+(x+.5f)*(358.f/2880)-.5f;
        float v=std::clamp((y+.5f)*(224.f/1800)-.5f,0.f,223.f);
        for(int j=0;j<2;j++) for(int i=0;i<2;i++) {
            int q=4*(384*std::min(223,int(v)+j)+int(u)+i);
            float d=0;
            for(int c=0;c<3;c++) {
                float t=native[c]-proxy[q+c];
                d+=t*t;
            }
            float r=1/(1+55*d);
            float w=r*(1-std::abs(u-int(u)-i))*(1-std::abs(v-int(v)-j));
            total+=w;
            best=std::max(best,r);
            for(int c=0;c<3;c++) sum[c]+=w*delta[q+c];
        }
        float confidence=std::min(1.f,3.5f*total)*best;
        float lum=(sum[0]+2*sum[1]+sum[2])*.25f;
        float gain=peak<=1?1:std::min(2.f,std::sqrt(peak))/(1+.35f*(peak-1));
        for(int c=0;c<3;c++) {
            float d=(lum+(sum[c]-lum)*confidence)*confidence*1.35f/(total+1e-6f);
            float base=src[p+c];
            float target=std::max(std::min(0.f,base),base+white*gain*(inv(std::max(0.f,native[c]+d))-inv(native[c])));
            float error=std::abs(dst[p+c]-target);
            if(!std::isfinite(error) || error>.002f) throw std::runtime_error("Sync HDR oracle mismatch");
            worst=std::max(worst,error);
        }
    }
    return worst;
}
