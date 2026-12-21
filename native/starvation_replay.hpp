#pragma once
#include "regional_motion.hpp"
#include <cstdint>

namespace hexen::replay {
// Lab only. A, B, C are consecutive real, perceptual RGB proxies from
// one generation. Never feed an extrapolation into matching or inference.
struct RealGuide {
    const std::vector<float>& rgb;
    uint64_t generation;
    double stamp_ms;
};
struct Step {
    float x=0, y=0;
    bool valid=false;
};
class Bridge {
    static constexpr int w=384,h=224,tile=8;
    static float distance(const float* a,const float* b) {
        return std::abs(a[0]-b[0])+std::abs(a[1]-b[1])+std::abs(a[2]-b[2]);
    }
    static Step motion(const float* a,const float* b) {
        int dx=0,dy=0;
        if (!RegionGuard::recover(a,b,w,h,dx,dy)) return {};
        // Around the integer minimum, solve the local two-axis brightness
        // constraint. Half-cell motion has equal cost at adjacent integers.
        float xx=0,xy=0,yy=0,xt=0,yt=0;
        for (int y=10;y<h-10;y+=5) for (int x=14+y%5;x<w-14;x+=5) {
            auto sample=b+3*((y+dy)*w+x+dx);
            const float t=a[3*(w*y+x)+1]-sample[1];
            if(std::abs(t)>.075f) continue;
            float gx=.5f*(sample[4]-sample[-2]);
            float gy=.5f*(sample[1+3*w]-sample[1-3*w]);
            if(std::abs(gx)+std::abs(gy)>.22f) continue;
            xx+=gx*gx; xy+=gx*gy; yy+=gy*gy; xt+=gx*t; yt+=gy*t;
        }
        float det=xx*yy-xy*xy;
        if (!(det>.001f && det>.02f*xx*yy)) return {};
        const float sx=std::clamp((xt*yy-yt*xy)/det,-1.f,1.f);
        const float sy=std::clamp((yt*xx-xt*xy)/det,-1.f,1.f);
        // A diagonal edge can move the integer optimum by a whole cell
        // on the secondary axis. Snap near-integer residuals symmetrically.
        auto snap=[](float v) {
            return std::abs(v-std::round(v))<.08f ? std::round(v) : v;
        };
        return {snap(dx+sx),snap(dy+sy),true};
    }
    // Reject repeat aliases on a second lattice. A second equally good
    // integer displacement makes even a perfectly aligned pan unsafe.
    static bool unique(const float* a,const float* b,int dx,int dy) {
        auto cost=[&](int x,int y) {
            float e=0;
            for (int j=9;j<h-9;j+=13)
                for (int i=18+j%7;i<w-18;i+=17)
                    e+=std::min(.25f,distance(&a[(j*w+i)*3],&b[((j+y)*w+i+x)*3]));
            return e;
        };
        const float best=cost(dx,dy);
        for (int d=-8;d<=8;d++) {
            if (std::abs(d)<=1) continue;
            if (std::abs(dx+d)<=16 && cost(dx+d,dy)<=1.1f*best+.25f) return false;
            if (std::abs(dy+d)<=8 && cost(dx,dy+d)<=1.1f*best+.25f) return false;
        }
        return true;
    }
  public:
    // Binary guard in C coordinates. Retain both ends of a warp near a
    // static HUD, reveal, or moving foreground. The GPU also checks bounds.
    std::array<uint8_t,w*h> mask{};
    Step predict(RealGuide a,RealGuide b,RealGuide c,double target_ms) {
        mask.fill(0);
        double ab=b.stamp_ms-a.stamp_ms,bc=c.stamp_ms-b.stamp_ms;
        double age=target_ms-c.stamp_ms;
        if (a.generation!=b.generation || b.generation!=c.generation ||
            !(ab>=8 && ab<=55 && bc>=8 && bc<=55 && std::abs(ab-bc)<=.2*bc &&
              age>=1.25*bc && age<=1.6*bc && age<=70) ||
            a.rgb.size()!=w*h*3 || b.rgb.size()!=w*h*3 || c.rgb.size()!=w*h*3) return {};
        const auto *p=a.rgb.data(), *q=b.rgb.data(), *r=c.rgb.data();
        Step v=motion(p,q), u=motion(q,r);
        if (!v.valid || !u.valid || !std::isfinite(u.x+u.y+v.x+v.y) ||
            std::abs(u.x)+std::abs(u.y)<1 ||
            std::abs(v.x*bc/ab-u.x)+std::abs(v.y*bc/ab-u.y)>.55) return {};
        int dx=int(std::round(u.x)),dy=int(std::round(u.y));
        if (!unique(q,r,dx,dy)) return {};
        const int ix=int(std::floor(u.x)),iy=int(std::floor(u.y));
        float fx=u.x-ix,fy=u.y-iy;
        int supported=0;
        for(int y=tile;y<h-tile;y+=tile) for(int x=tile;x<w-tile;x+=tile) {
            if(x-ix<1 || x-ix+tile>w) continue;
            float same=0,shift=0;
            int outliers=0;
            for(int j=0;j<tile;j++) for(int i=0;i<tile;i++) {
                int k=(y+j)*w+x+i;
                float still=distance(r+k*3,q+k*3);
                auto source=q+(k-iy*w-ix)*3;
                float moved=0;
                for(int ch=0;ch<3;ch++) {
                    float hi=source[ch]*(1-fx)+source[ch-3]*fx;
                    float lo=source[ch-w*3]*(1-fx)+source[ch-w*3-3]*fx;
                    moved+=std::abs(r[k*3+ch]-((1-fy)*hi+fy*lo));
                }
                same+=still;
                shift+=moved;
                outliers+=moved>.16f && moved>still;
            }
            if (!(shift<.55f*same && shift<4 && outliers<=1)) continue;
            for(int j=0;j<tile;j++) std::fill_n(&mask[(y+j)*w+x],tile,1);
            ++supported;
        }
        if(supported<300) {mask.fill(0);return {};}
        // One period maximum even on a longer drought. No second warp.
        return u;
    }
};
} // namespace hexen::replay
