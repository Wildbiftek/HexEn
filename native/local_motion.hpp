#pragma once
#include <algorithm>
#include <array>
#include <arm_neon.h>
#include <cmath>
#include <cstring>
#include <vector>
#include "returnal_fast_pool.hpp"
#include "motion_field.hpp"
#include "camera_alignment.hpp"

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
    struct Strip { int matches = 0, traced = 0, learned = 0; int exact = 0; };
    struct TileVec {
        float rx = 0.f;
        float ry = 0.f;
        float base = 0.f;
        uint8_t state=0; // static, matched, ambiguous, or traced
        float priority=0;
        int row=-1;
    };
    std::vector<Strip> strips_;
    std::vector<TileVec> grid_;
    std::vector<float> proxy_, edit_;
    int blocks_ = 0, traced_ = 0;
    struct Step {
        double from=0, to=0;
        std::vector<TileVec> vectors;
    };
    std::array<Step,6> path_;
    std::vector<float> previous_;
    int width_=0, height_=0, next_=0;
    double stamp_=0;

    // Walk the original guides backward. Sample the published edit only once,
    // and only if the endpoint agrees with the inferred path.
    bool trace(int x,int y,int gx,int gy,double key,int cols,int stride,
               const float* ref,const float* target,TileVec& cell) const {
        float u=float(x+gx+tile/2), v=float(y+gy+tile/2);
        double t=stamp_;
        int hops=0;
        for(int i=0;i<6 && t>key;++i) {
            const auto& step=path_[(next_+5-i)%6];
            if(step.to!=t || step.from<key || !(u>=0 && v>=0 && u<width_ && v<height_)) return false;
            const auto& delta=step.vectors[(int(v)/tile)*cols+int(u)/tile];
            if(!delta.state) return false;
            u+=delta.rx; v+=delta.ry;
            t=step.from;
            ++hops;
        }
        if(t!=key || hops<2) return false;
        const int dx=int(std::lround(u))-x-tile/2, dy=int(std::lround(v))-y-tile/2;
        if((!dx && !dy) || x+dx<0 || y+dy<0 || x+dx+tile>width_ || y+dy+tile>height_) return false;
        const float cost=sample_tile_cost(ref,target,stride,dx,dy);
        if(!(cost<std::min(48*.040f,cell.base*.55f))) return false;
        cell={float(dx),float(dy),cell.base,3}; // Verified only for this tile. Never vote for a neighbor.
        return true;
    }

    static float sample_tile_cost(const float* ref, const float* cur, int stride, int x, int y) {
        const int offsets[] = {2*stride+6, 5*stride+27, 10*stride+6, 13*stride+27};
        const float* p = ref + y*stride + 3*x;
        auto a=vdupq_n_f32(0), b=a, c=a;
        for (int i=0; i<4; ++i) {
            const float* f=p+offsets[i];
            const float* s=cur+offsets[i];
            a=vaddq_f32(a,vabdq_f32(vld1q_f32(f),vld1q_f32(s)));
            b=vaddq_f32(b,vabdq_f32(vld1q_f32(f+4),vld1q_f32(s+4)));
            c=vaddq_f32(c,vabdq_f32(vld1q_f32(f+8),vld1q_f32(s+8)));
        }
        return vaddvq_f32(vaddq_f32(vaddq_f32(a,b),c));
    }

    // Search residual motion at staggered locations across the block. Each
    // sample row covers four consecutive RGB pixels with three vector loads.
    static bool match(const float* ref, const float* cur, int stride,
                      int gx, int gy, float& rx, float& ry, float* out_base = nullptr,
                      bool allow_zero_subpx = true, int seed_x=0,int seed_y=0) {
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
        if (out_base) *out_base = base;
        if (base < 48*0.014f) return false;
        int bx=0, by=0;
        const float limit=std::min(48*0.045f,base*0.60f);
        float best=base, second=base, other_best=1e9f;
        auto test = [&](int x,int y) {
            if (std::abs(x)>8 || std::abs(y)>8 || (x==bx && y==by)) return;
            const float v=cost(x,y);
            if (x || y) other_best=std::min(other_best,v);
            if (v<best) { second=best; best=v; bx=x; by=y; }
            else second=std::min(second,v);
        };
        // Camera proposes a source offset. Local evidence must still win
        // against the baseline and stationary foreground, including ties.
        if(seed_x || seed_y) test(seed_x,seed_y);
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
        auto refine_curv = [&](float left,float right,float min_curv) {
            float curvature=left+right-2*best;
            if (best<0.001f || left<best || right<best || curvature<min_curv) return 0.f;
            return std::clamp(0.5f*(left-right)/curvature,-0.5f,0.5f);
        };
        // Sub-pixel residual refinement around (0,0): eliminates the half-cell
        // detachment snap when independently moving/foreground objects cross +-0.5 cells.
        if (!bx && !by) {
            if (!allow_zero_subpx || base >= 48*0.075f || other_best < base + 0.012f) return false;
            const float l=cost(-1,0), r=cost(1,0);
            const float u=cost(0,-1), d=cost(0,1);
            if (std::min({l,r,u,d}) < base) return false;
            if (!((l > base && r > base) || (u > base && d > base))) return false;
            const float rx0 = refine_curv(l, r, 0.015f);
            const float ry0 = refine_curv(u, d, 0.015f);
            if (rx0*rx0 + ry0*ry0 < 0.01f) return false;
            rx = rx0;
            ry = ry0;
            return true;
        }
        // A second equally plausible location (e.g. the next fence post)
        // can carry a different neural edit even when its colors match.
        if (best >= limit || second < best+0.012f) return false;
        // Reject flat/ambiguous matches. Refine each peak to a fraction of
        // a proxy pixel. One extra cell of padding is reserved for this step.
        const float l=cost(bx-1,by), r=cost(bx+1,by);
        const float u=cost(bx,by-1), d=cost(bx,by+1);
        if (std::min({l,r,u,d}) < best + 0.012f) return false;
        rx=float(bx)+refine_curv(l,r,0.02f);
        ry=float(by)+refine_curv(u,d,0.02f);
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
    int traced() const { return traced_; }
    void clear_path() {
        stamp_=0; next_=0;
        for(auto& step:path_) step.to=0;
    }
    void observe(ProxyView cur,int w,int h,double now,returnal_fast::ThreadPool& pool) {
        if(w<48 || h<48 || cur.size()!=size_t(w)*h*3 || !(now>0)) { clear_path(); return; }
        if(w!=width_ || h!=height_ || now<stamp_ || now-stamp_>70) clear_path();
        if(stamp_==now) return;
        if(stamp_) {
            auto& step=path_[next_];
            int cols=(w+tile-1)/tile,rows=(h+tile-1)/tile;
            step.vectors.assign(cols*rows,{});
            step.to=now; step.from=stamp_;
            pool.parallel_for([&](int band,int bands) {
                for(int ty=1+band;ty*tile+tile+9<=h;ty+=bands)
                    for(int tx=1;tx*tile+tile+9<=w;++tx) {
                        int p=3*(ty*tile*w+tx*tile);
                        float dx=0,dy=0,base=0;
                        auto& m=step.vectors[ty*cols+tx];
                        if(match(previous_.data()+p,cur.data()+p,3*w,0,0,dx,dy,&base))
                            m={dx,dy,base,1};
                        else if(base<48*.014f) m.state=1;
                    }
            });
            next_=(next_+1)%6;
        }
        previous_.assign(cur.data(),cur.data()+cur.size());
        stamp_=now; width_=w; height_=h;
    }
    const float* row(const float* original, int y, int stride, bool proxy) const {
        const float* p=strips_[y/tile].matches ? (proxy ? proxy_ : edit_).data() : original;
        return p+size_t(y)*stride;
    }

    bool build(const std::vector<float>& ref,const std::vector<float>& delta,
               ProxyView cur,int w,int h,int gx,int gy,returnal_fast::ThreadPool& pool,
               double key=0,double now=0,hexen::motion::Batch* network=nullptr,
               const hexen::camera::Rotation* camera=nullptr) {
        blocks_=traced_=0;
        const bool history=key>0 && stamp_==now && now>key && now-key<=150 && w==width_ && h==height_;
        if (w<48 || h<48 || ref.size()!=size_t(w)*h*3 || delta.size()!=ref.size() ||
            cur.size()!=ref.size()) return false;
        // An exact retained frame has zero residual in every tile.
        if (cur.data()==ref.data() && !gx && !gy) return false;
        const int stride=3*w, rows=(h+tile-1)/tile, cols=(w+tile-1)/tile;
        strips_.assign(rows,{});
        grid_.assign(size_t(rows)*size_t(cols),{});
        proxy_.resize(ref.size());
        edit_.resize(ref.size());
        // Pass 1: per-tile sub-pixel residual matching across the interior tile grid.
        pool.parallel_for([&](int band,int bands) {
            for (int s=band;s<rows;s+=bands) {
                const int y=s*tile;
                if (y<9 || y+tile+9>h || y+gy<0 || y+gy+tile>h) continue;
                const int start=y*stride;
                for (int tx=1; tx*tile+tile+9<=w; ++tx) {
                    const int x=tx*tile;
                    if (x+gx<0 || x+gx+tile>w) continue;
                    const int i=start+x*3;
                    const auto* target=cur.data()+((y+gy)*stride+3*(x+gx));
                    float rx=0.f, ry=0.f, base=0.f;
                    auto& cell = grid_[size_t(s)*size_t(cols)+size_t(tx)];
                    int sx=0,sy=0;
                    if(camera) {
                        const float u=x+(tile-1)*.5f,v=y+(tile-1)*.5f;
                        auto q=camera->source(u+gx,v+gy);
                        if(std::abs(q.x-u)<=8 && std::abs(q.y-v)<=8) {
                            sx=int(std::round(q.x-u)); sy=int(std::round(q.y-v));
                        }
                    }
                    if (match(ref.data()+i,target,stride,gx,gy,rx,ry,&base,(gx != 0 || gy != 0),sx,sy)) {
                        cell = {rx, ry, base, 1};
                    } else if (base >= 48*0.014f) {
                        cell = {0.f, 0.f, base, 2};
                        if(history && trace(x,y,gx,gy,key,cols,stride,ref.data()+i,target,cell))
                            ++strips_[s].traced;
                    }
                    if(network && cell.state && cell.state!=3) {
                        const int ax=int(std::round(cell.rx)),ay=int(std::round(cell.ry));
                        const float* anchor=ref.data()+i+ay*stride+ax*3;
                        const float center=sample_tile_cost(anchor,target,stride,0,0);
                        if(center==0 && cell.state==1 && ax==cell.rx && ay==cell.ry) {
                            // The independent validation score is already zero
                            // when all RGB rows agree. No model can beat it.
                            int j=0;
                            while(j<tile && !std::memcmp(anchor+j*stride,target+j*stride,
                                                        tile*3*sizeof(float))) ++j;
                            if(j==tile) { ++strips_[s].exact; continue; }
                        }
                        // Ignore near-perfect matches and gross occlusions. Ambiguous
                        // motion has first claim on the limited residual budget.
                        if(center>48*.004f && center<48*.10f)
                            cell.priority=(cell.state==2?2.f:1.f)*std::min(center,48*.05f);
                    }
                }
            }
        });
        const uint16_t* learned=nullptr;
        if(network) {
            int exact=0;
            for(auto& s:strips_) exact+=s.exact;
            network->pan_tiles+=exact;
            network->pan_frames+=exact>0;
            int n=network->choose(rows*cols,[&](int k){return grid_[k].priority;});
            auto* features=n?network->begin(n):nullptr;
            if(features) {
                pool.compose_rows(n,[&](int,int first,int last){
                    for(int row=first;row<last;++row) {
                        const int k=network->indices[row],x=k%cols*tile,y=k/cols*tile;
                        auto& cell=grid_[k];
                        cell.row=row;
                        const int ax=int(std::round(cell.rx)),ay=int(std::round(cell.ry));
                        const auto* anchor=ref.data()+(y+ay)*stride+3*(x+ax);
                        const auto* target=cur.data()+(y+gy)*stride+3*(x+gx);
                        hexen::motion::encode(features+32*row,false,[&](int u,int v){
                            return sample_tile_cost(anchor,target,stride,u,v)/48.f;
                        });
                    }
                });
                network->packed+=n;
                learned=network->infer();
            }
        }
        // Pass 2: rescue ambiguous moving tiles using 3x3 valid-neighbor consensus
        // (eliminating single-tile on/off patch popping on periodic textures), then warp.
        pool.parallel_for([&](int band,int bands) {
            for (int s=band;s<rows;s+=bands) {
                const int y=s*tile;
                if (y<9 || y+tile+9>h || y+gy<0 || y+gy+tile>h) continue;
                const int start=y*stride;
                for (int tx=1; tx*tile+tile+9<=w; ++tx) {
                    const int x=tx*tile;
                    if (x+gx<0 || x+gx+tile>w) continue;
                    const TileVec tv = grid_[size_t(s)*size_t(cols)+size_t(tx)];
                    if (tv.state == 0) continue;
                    const int i=start+x*3;
                    const auto* target=cur.data()+((y+gy)*stride+3*(x+gx));
                    float rx = tv.rx, ry = tv.ry;
                    bool use_tile = (tv.state == 1 || tv.state == 3);
                    if (tv.state == 2) {
                        float nrx[8], nry[8];
                        int ncnt = 0;
                        for (int dy=-1; dy<=1; ++dy) {
                            const int ns = s + dy;
                            if (ns < 0 || ns >= rows) continue;
                            for (int dx=-1; dx<=1; ++dx) {
                                if (!dx && !dy) continue;
                                const int ntx = tx + dx;
                                if (ntx < 0 || ntx >= cols) continue;
                                const TileVec& nb = grid_[size_t(ns)*size_t(cols)+size_t(ntx)];
                                if (nb.state == 1 && ncnt < 8) {
                                    nrx[ncnt] = nb.rx;
                                    nry[ncnt] = nb.ry;
                                    ++ncnt;
                                }
                            }
                        }
                        if (ncnt >= 2) {
                            int best_cluster = 0;
                            float best_cx = 0.f, best_cy = 0.f;
                            for (int a=0; a<ncnt; ++a) {
                                int cnt = 0;
                                float sx = 0.f, sy = 0.f;
                                for (int b=0; b<ncnt; ++b) {
                                    if (std::fabs(nrx[b] - nrx[a]) + std::fabs(nry[b] - nry[a]) <= 1.25f) {
                                        sx += nrx[b];
                                        sy += nry[b];
                                        ++cnt;
                                    }
                                }
                                if (cnt > best_cluster) {
                                    best_cluster = cnt;
                                    best_cx = sx / float(cnt);
                                    best_cy = sy / float(cnt);
                                }
                            }
                            if (best_cluster >= 2 && std::fabs(best_cx) <= 8.f && std::fabs(best_cy) <= 8.f &&
                                (best_cx*best_cx + best_cy*best_cy) >= 0.01f) {
                                const int ix = std::clamp(int(std::lround(best_cx)), -8, 8);
                                const int iy = std::clamp(int(std::lround(best_cy)), -8, 8);
                                const float c_nb = sample_tile_cost(ref.data()+i, target, stride, ix, iy);
                                if (c_nb < std::min(48*0.048f, tv.base*0.72f)) {
                                    rx = best_cx;
                                    ry = best_cy;
                                    use_tile = true;
                                }
                            }
                        }
                    }
                    if(learned && tv.row>=0) {
                        float u,v;
                        if(hexen::motion::residual(learned+4*tv.row,u,v)) {
                            u+=std::round(tv.rx); v+=std::round(tv.ry);
                            auto cost=[&](float dx,float dy) {
                                int ix=int(std::floor(dx)),iy=int(std::floor(dy));
                                const float fx=dx-ix,fy=dy-iy;
                                float e=0;
                                for(int j=1;j<16;j+=4) for(int k=1;k<16;k+=4) {
                                    int p=j*stride+3*k;
                                    const float* a=ref.data()+i+p+iy*stride+3*ix;
                                    for(int c=0;c<3;++c) {
                                        float top=a[c]+(a[c+3]-a[c])*fx;
                                        float bottom=a[c+stride]+(a[c+stride+3]-a[c+stride])*fx;
                                        e+=std::abs(top+(bottom-top)*fy-target[p+c]);
                                    }
                                }
                                return e;
                            };
                            if(std::abs(u)<=8 && std::abs(v)<=8 &&
                               cost(u,v)<std::min(48*.04f,.9f*cost(use_tile?rx:0,use_tile?ry:0))) {
                                use_tile=true; rx=u; ry=v;
                                ++strips_[s].learned;
                            }
                        }
                    }
                    if (!use_tile) continue;
                    if (strips_[s].matches++ == 0) {
                        std::memcpy(proxy_.data()+start,ref.data()+start,tile*stride*sizeof(float));
                        std::memcpy(edit_.data()+start,delta.data()+start,tile*stride*sizeof(float));
                    }
                    const auto apply = rx==std::floor(rx) && ry==std::floor(ry) ? warp<true> : warp<false>;
                    apply(ref.data()+i,delta.data()+i,target,proxy_.data()+i,edit_.data()+i,stride,rx,ry);
                }
            }
        });
        for (auto s: strips_) { blocks_+=s.matches; traced_+=s.traced; if(network) network->accepted+=s.learned; }
        return blocks_>0;
    }
};

} // namespace universal_teacher
