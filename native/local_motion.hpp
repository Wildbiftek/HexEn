#pragma once
#include <algorithm>
#include <arm_neon.h>
#include <cmath>
#include <cstring>
#include <vector>
#include "returnal_fast_pool.hpp"

namespace universal_teacher {

// Snapshot vector metadata on the dispatch thread before handing ownership
// of a buffer to the worker. No vector metadata is read through this view.
class ProxyView {
    const float* ptr_;
    size_t size_;
public:
    ProxyView(const std::vector<float>& v) : ptr_(v.data()), size_(v.size()) {}
    const float* data() const { return ptr_; }
    size_t size() const { return size_; }
};

// Display-only scratch, owned by the consumer. Coordinates stay in the
// published grid so composition can keep its ordinary global translation.
class LocalMotion {
    static constexpr int tile = 16;
    struct Strip { int matches = 0; };
    std::vector<Strip> strips_;
    std::vector<float> proxy_, edit_;
    int blocks_ = 0;

    // Search residual motion at staggered locations across the block. Each
    // sample row covers four consecutive RGB pixels with three vector loads.
    static bool match(const float* ref, const float* cur, int stride,
                      int gx, int gy, float& rx, float& ry) {
        float32x4_t samples[12];
        const int offsets[] = {2*stride+6, 5*stride+27, 10*stride+6, 13*stride+27};
        for (int i=0; i<4; ++i)
            for (int j=0; j<3; ++j)
                samples[i*3+j] = vld1q_f32(cur+offsets[i]+4*j);
        auto cost = [&](int x, int y) {
            const float* p = ref + y*stride + 3*x;
            auto a=vdupq_n_f32(0), b=a, c=a;
            for (int i=0; i<4; ++i) {
                const float* f=p+offsets[i];
                a=vaddq_f32(a,vabdq_f32(vld1q_f32(f),samples[3*i]));
                b=vaddq_f32(b,vabdq_f32(vld1q_f32(f+4),samples[3*i+1]));
                c=vaddq_f32(c,vabdq_f32(vld1q_f32(f+8),samples[3*i+2]));
            }
            return vaddvq_f32(vaddq_f32(vaddq_f32(a,b),c));
        };
        const float base=cost(0,0);
        if (base < 48*0.014f) return false;
        int bx=0, by=0;
        const float limit=std::min(48*0.045f,base*0.60f);
        float best=base, second=base;
        auto test = [&](int x,int y) {
            if (std::abs(x)>8 || std::abs(y)>8 || (x==bx && y==by)) return;
            const float v=cost(x,y);
            if (v<best) { second=best; best=v; bx=x; by=y; }
            else second=std::min(second,v);
        };
        test(gx,gy);  // Stationary foreground during a camera pan.
        if (best > 0.001f) {
            for (int y=-8;y<=8;y+=4)
                for (int x=-8;x<=8;x+=4) test(x,y);
            for (int step : {2,1}) {
                const int cx=bx, cy=by;
                for (int y=cy-step;y<=cy+step;y+=step)
                    for (int x=cx-step;x<=cx+step;x+=step) test(x,y);
            }
        }
        // Fine texture can have a one-pixel-wide minimum between all coarse
        // samples. On a failed high-contrast search, screen every integer
        // offset with two distant RGB landmarks before scoring the full block.
        if (best >= limit && base > 48*0.08f) {
            for (int y=-8; y<=8; ++y) {
                for (int x=-8; x<=8; ++x) {
                    const float* p=ref+y*stride+3*x;
                    const auto a=vabdq_f32(vld1q_f32(p+offsets[0]),samples[0]);
                    const auto b=vabdq_f32(vld1q_f32(p+offsets[3]+8),samples[11]);
                    if (vaddvq_f32(vaddq_f32(a,b)) < 8*0.035f) test(x,y);
                }
            }
        }
        // A second equally plausible location (e.g. the next fence post)
        // can carry a different neural edit even when its colors match.
        if ((!bx && !by) || best >= limit || second < best+0.012f) return false;
        // Reject flat/ambiguous matches. Refine each peak to a fraction of
        // a proxy pixel. One extra cell of padding is reserved for this step.
        auto refine = [&](float left,float right) {
            float curvature=left+right-2*best;
            if (best<0.001f || left<best || right<best || curvature<0.02f) return 0.f;
            return std::clamp(0.5f*(left-right)/curvature,-0.5f,0.5f);
        };
        const float l=cost(bx-1,by), r=cost(bx+1,by);
        const float u=cost(bx,by-1), d=cost(bx,by+1);
        if (std::min({l,r,u,d}) < best + 0.012f) return false;
        rx=float(bx)+refine(l,r);
        ry=float(by)+refine(u,d);
        return true;
    }

    template<bool integer>
    static void warp(const float* ref,const float* delta,const float* cur,
                     float* out_ref,float* out_delta,int stride,float rx,float ry) {
        const int ix=int(std::floor(rx)), iy=int(std::floor(ry));
        const int offset=iy*stride+ix*3;
        const float fx=rx-ix, fy=ry-iy;
        for (int y=0; y<tile; ++y) {
            for (int x=0; x<tile; x+=4) {
                const int i=y*stride+x*3;
                auto sample = [&](const float* v) {
                    const float* p=v+i+offset;
                    auto a=vld3q_f32(p);
                    if constexpr (integer) return a;
                    auto b=vld3q_f32(p+3);
                    auto c=vld3q_f32(p+stride), d=vld3q_f32(p+stride+3);
                    for (int k=0;k<3;++k) {
                        auto top=vfmaq_n_f32(a.val[k],vsubq_f32(b.val[k],a.val[k]),fx);
                        auto bottom=vfmaq_n_f32(c.val[k],vsubq_f32(d.val[k],c.val[k]),fx);
                        a.val[k]=vfmaq_n_f32(top,vsubq_f32(bottom,top),fy);
                    }
                    return a;
                };
                const auto target=vld3q_f32(cur+i), original=vld3q_f32(ref+i);
                auto aligned=sample(ref);
                auto error = [&](float32x4x3_t v) {
                    auto a=vabdq_f32(target.val[0],v.val[0]);
                    auto b=vabdq_f32(target.val[1],v.val[1]);
                    return vaddq_f32(vaddq_f32(a,b),vabdq_f32(target.val[2],v.val[2]));
                };
                // A tile vector may cross an occlusion or HUD edge. Trust only
                // pixels whose new correspondence is both close and better.
                const auto local=error(aligned);
                const auto gain=vmulq_n_f32(vsubq_f32(error(original),local),24.f);
                auto alpha=vminq_f32(gain,vmulq_n_f32(vsubq_f32(vdupq_n_f32(.18f),local),10.f));
                alpha=vmaxq_f32(vdupq_n_f32(0.f),vminq_f32(vdupq_n_f32(1.f),alpha));
                auto blend = [&](float32x4x3_t src,float32x4x3_t shifted,float* dst) {
                    for (int k=0;k<3;++k)
                        src.val[k]=vfmaq_f32(src.val[k],vsubq_f32(shifted.val[k],src.val[k]),alpha);
                    vst3q_f32(dst+i,src);
                };
                blend(original,aligned,out_ref);
                blend(vld3q_f32(delta+i),sample(delta),out_delta);
            }
        }
    }

public:
    // Caller guarantees a nine-pixel halo around the 16x16 reference tile.
    // Returns a current-to-previous residual in proxy pixels.
    static bool match_residual(const float* ref,const float* cur,int stride,
                               int gx,int gy,float& rx,float& ry) {
        return match(ref,cur,stride,gx,gy,rx,ry);
    }
    int blocks() const { return blocks_; }
    const float* row(const float* original, int y, int stride, bool proxy) const {
        const float* p=strips_[y/tile].matches ? (proxy ? proxy_ : edit_).data() : original;
        return p+size_t(y)*stride;
    }

    bool build(const std::vector<float>& ref,const std::vector<float>& delta,
               ProxyView cur,int w,int h,int gx,int gy,returnal_fast::ThreadPool& pool) {
        blocks_=0;
        if (w<48 || h<48 || ref.size()!=size_t(w)*h*3 || delta.size()!=ref.size() ||
            cur.size()!=ref.size()) return false;
        const int stride=3*w, count=(h+tile-1)/tile;
        strips_.assign(count,{});
        proxy_.resize(ref.size());
        edit_.resize(ref.size());
        pool.parallel_for([&](int band,int bands) {
            for (int s=band;s<count;s+=bands) {
                const int y=s*tile;
                if (y<9 || y+tile+9>h || y+gy<0 || y+gy+tile>h) continue;
                const int start=y*stride;
                for (int x=tile;x+tile+9<=w;x+=tile) {
                    if (x+gx<0 || x+gx+tile>w) continue;
                    const int i=start+x*3;
                    const auto* target=cur.data()+((y+gy)*stride+3*(x+gx));
                    float rx,ry;
                    if (!match(ref.data()+i,target,stride,gx,gy,rx,ry)) continue;
                    if (strips_[s].matches++ == 0) {
                        std::memcpy(proxy_.data()+start,ref.data()+start,tile*stride*sizeof(float));
                        std::memcpy(edit_.data()+start,delta.data()+start,tile*stride*sizeof(float));
                    }
                    const auto apply = rx==std::floor(rx) && ry==std::floor(ry) ? warp<true> : warp<false>;
                    apply(ref.data()+i,delta.data()+i,target,proxy_.data()+i,edit_.data()+i,stride,rx,ry);
                }
            }
        });
        for (auto s: strips_) blocks_+=s.matches;
        return blocks_>0;
    }
};

} // namespace universal_teacher
