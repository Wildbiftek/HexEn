#pragma once
#include <algorithm>
#include <array>
#include <arm_neon.h>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>
#include "returnal_fast_pool.hpp"
#include "motion_field.hpp"
#include "camera_alignment.hpp"
#include "flow_steps.hpp"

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

    struct CoarseBlock {
        float dx = 0.f, dy = 0.f;
        float cost = 1e9f, cost0 = 0.f;
        bool valid = false;
    };

    struct LensModel {
        float tx = 0.f, ty = 0.f, z = 0.f, r = 0.f, k = 0.f;
        bool valid = false;
        int inliers = 0;
        void eval(float u, float v, float& dx, float& dy) const {
            const float radial = z + k * (u * tx + v * ty);
            dx = tx + u * radial - r * v;
            dy = ty + v * radial + r * u;
        }
        float depth_scale(float u, float v, float mdx, float mdy) const {
            float pdx, pdy;
            eval(u, v, pdx, pdy);
            const float mag2 = pdx * pdx + pdy * pdy;
            if (mag2 < 4.0f) return 0.f;
            const float dot = pdx * mdx + pdy * mdy;
            if (dot <= 0.f || std::fabs(pdx * mdy - pdy * mdx) > 0.28f * dot) return 0.f;
            const float sc = dot / mag2;
            return (sc >= 0.4f && sc <= 3.5f) ? sc : 0.f;
        }
    };

    struct PyrLevel {
        int w = 0, h = 0;
        std::vector<uint8_t> luma;
        std::vector<uint8_t> census;
    };

    struct Pyramid {
        uint64_t seq = 0;
        int w = 0, h = 0;
        PyrLevel lv[4]; // 1/1, 1/2, 1/4, 1/8
        std::vector<float> rgb8; // 1/8-res RGB for flat-color chroma separation
    };

    struct FlowCell {
        float vx = 0.f, vy = 0.f;
        float cost = 1e9f;
        uint8_t state = 0;   // 0=invalid, 1=confident, 2=weak
        uint8_t occluded = 0;
    };

    Pyramid ref_pyr_, cur_pyr_;
    std::vector<CoarseBlock> coarse_blocks_, prev_coarse_;
    int coarse_nx_ = 0, coarse_ny_ = 0;
    int prev_nx_ = 0, prev_ny_ = 0, prev_w_ = 0, prev_h_ = 0;
    double prev_key_ms_ = 0.0, prev_target_ms_ = 0.0;
    LensModel lens_{};
    std::vector<FlowCell> flow2_, flow1_, bwd1_, flow0_;
    uint64_t last_hidden_tiles_ = 0, last_weak_tiles_ = 0, last_total_tiles_ = 0;

    static void build_census_level(PyrLevel& lv, int rad, returnal_fast::ThreadPool& pool) {
        const int w = lv.w, h = lv.h;
        lv.census.resize(size_t(w) * size_t(h));
        const uint8_t* src = lv.luma.data();
        uint8_t* dst = lv.census.data();
        const int ox[8] = {-rad, 0, rad, -rad, rad, -rad, 0, rad};
        const int oy[8] = {-rad, -rad, -rad, 0, 0, rad, rad, rad};
        auto run_rows = [&](int y0, int y1) {
            const uint8x16_t v_dz = vdupq_n_u8(2);
            for (int y = y0; y < y1; ++y) {
                uint8_t* drow = dst + size_t(y) * size_t(w);
                if (y < rad || y >= h - rad) {
                    for (int x = 0; x < w; ++x) {
                        const int c = int(src[size_t(y) * w + x]) + 2;
                        uint8_t mask = 0;
                        for (int k = 0; k < 8; ++k) {
                            const int ny = std::clamp(y + oy[k], 0, h - 1);
                            const int nx = std::clamp(x + ox[k], 0, w - 1);
                            if (int(src[size_t(ny) * w + nx]) > c) mask |= uint8_t(1u << k);
                        }
                        drow[x] = mask;
                    }
                    continue;
                }
                const uint8_t* r_up = src + size_t(y - rad) * size_t(w);
                const uint8_t* r_md = src + size_t(y) * size_t(w);
                const uint8_t* r_dn = src + size_t(y + rad) * size_t(w);
                for (int x = 0; x < std::min(rad, w); ++x) {
                    const int c = int(r_md[x]) + 2;
                    uint8_t mask = 0;
                    for (int k = 0; k < 8; ++k) {
                        const int nx = std::clamp(x + ox[k], 0, w - 1);
                        const uint8_t* rr = (oy[k] < 0) ? r_up : (oy[k] > 0 ? r_dn : r_md);
                        if (int(rr[nx]) > c) mask |= uint8_t(1u << k);
                    }
                    drow[x] = mask;
                }
                int x = rad;
                for (; x + 16 <= w - rad; x += 16) {
                    const uint8x16_t vc = vqaddq_u8(vld1q_u8(r_md + x), v_dz);
                    uint8x16_t m = vandq_u8(vcgtq_u8(vld1q_u8(r_up + x - rad), vc), vdupq_n_u8(1));
                    m = vorrq_u8(m, vandq_u8(vcgtq_u8(vld1q_u8(r_up + x), vc), vdupq_n_u8(2)));
                    m = vorrq_u8(m, vandq_u8(vcgtq_u8(vld1q_u8(r_up + x + rad), vc), vdupq_n_u8(4)));
                    m = vorrq_u8(m, vandq_u8(vcgtq_u8(vld1q_u8(r_md + x - rad), vc), vdupq_n_u8(8)));
                    m = vorrq_u8(m, vandq_u8(vcgtq_u8(vld1q_u8(r_md + x + rad), vc), vdupq_n_u8(16)));
                    m = vorrq_u8(m, vandq_u8(vcgtq_u8(vld1q_u8(r_dn + x - rad), vc), vdupq_n_u8(32)));
                    m = vorrq_u8(m, vandq_u8(vcgtq_u8(vld1q_u8(r_dn + x), vc), vdupq_n_u8(64)));
                    m = vorrq_u8(m, vandq_u8(vcgtq_u8(vld1q_u8(r_dn + x + rad), vc), vdupq_n_u8(128)));
                    vst1q_u8(drow + x, m);
                }
                for (; x < w; ++x) {
                    const int c = int(r_md[x]) + 2;
                    uint8_t mask = 0;
                    for (int k = 0; k < 8; ++k) {
                        const int nx = std::clamp(x + ox[k], 0, w - 1);
                        const uint8_t* rr = (oy[k] < 0) ? r_up : (oy[k] > 0 ? r_dn : r_md);
                        if (int(rr[nx]) > c) mask |= uint8_t(1u << k);
                    }
                    drow[x] = mask;
                }
            }
        };
        if (h >= 120) {
            pool.parallel_for([&](int band, int bands) {
                run_rows((h * band) / bands, (h * (band + 1)) / bands);
            });
        } else {
            run_rows(0, h);
        }
    }

    static void build_pyramid(const float* src, int w, int h, Pyramid& pyr,
                              returnal_fast::ThreadPool& pool, uint64_t ref_seq) {
        if (ref_seq != 0 && pyr.seq == ref_seq && pyr.w == w && pyr.h == h &&
            pyr.lv[0].luma.size() == size_t(w) * size_t(h)) {
            return;
        }
        pyr.seq = ref_seq;
        pyr.w = w;
        pyr.h = h;
        pyr.lv[0].w = w; pyr.lv[0].h = h;
        pyr.lv[0].luma.resize(size_t(w) * size_t(h));
        const int stride = w * 3;
        // L0 luma from FP32 RGB via ARM64 NEON.
        pool.parallel_for([&](int band, int bands) {
            const int y0 = (h * band) / bands, y1 = (h * (band + 1)) / bands;
            const float32x4_t v_0 = vdupq_n_f32(0.f), v_255 = vdupq_n_f32(255.f);
            const float32x4_t v_q = vdupq_n_f32(63.75f), v_h = vdupq_n_f32(127.5f);
            for (int y = y0; y < y1; ++y) {
                const float* row = src + size_t(y) * stride;
                uint8_t* dst = pyr.lv[0].luma.data() + size_t(y) * size_t(w);
                int x = 0;
                for (; x + 8 <= w; x += 8) {
                    const auto a = vld3q_f32(row + x * 3);
                    const auto b = vld3q_f32(row + (x + 4) * 3);
                    const auto la = vminq_f32(v_255, vmaxq_f32(v_0, vfmaq_f32(vfmaq_f32(vmulq_f32(a.val[0], v_q), a.val[1], v_h), a.val[2], v_q)));
                    const auto lb = vminq_f32(v_255, vmaxq_f32(v_0, vfmaq_f32(vfmaq_f32(vmulq_f32(b.val[0], v_q), b.val[1], v_h), b.val[2], v_q)));
                    const uint16x8_t u16 = vcombine_u16(vqmovn_u32(vcvtnq_u32_f32(la)), vqmovn_u32(vcvtnq_u32_f32(lb)));
                    vst1_u8(dst + x, vqmovn_u16(u16));
                }
                for (; x < w; ++x) {
                    const float l = 0.25f * row[x * 3 + 0] + 0.50f * row[x * 3 + 1] + 0.25f * row[x * 3 + 2];
                    dst[x] = uint8_t(std::clamp(int(std::lround(l * 255.f)), 0, 255));
                }
            }
        });
        // Decimate 2x2 box down to L1, L2, L3.
        for (int lev = 1; lev < 4; ++lev) {
            const auto& prev = pyr.lv[lev - 1];
            auto& cur = pyr.lv[lev];
            cur.w = std::max(8, prev.w / 2);
            cur.h = std::max(8, prev.h / 2);
            cur.luma.resize(size_t(cur.w) * size_t(cur.h));
            const int pw = prev.w, cw = cur.w, ch = cur.h;
            const uint8_t* p = prev.luma.data();
            uint8_t* d = cur.luma.data();
            for (int y = 0; y < ch; ++y) {
                const uint8_t* r0 = p + size_t(y * 2) * size_t(pw);
                const uint8_t* r1 = p + size_t(std::min(prev.h - 1, y * 2 + 1)) * size_t(pw);
                uint8_t* dr = d + size_t(y) * size_t(cw);
                int x = 0;
                for (; x + 8 <= cw; x += 8) {
                    const uint8x8x2_t a = vld2_u8(r0 + x * 2);
                    const uint8x8x2_t b = vld2_u8(r1 + x * 2);
                    const uint8x8_t top = vrhadd_u8(a.val[0], a.val[1]);
                    const uint8x8_t bot = vrhadd_u8(b.val[0], b.val[1]);
                    vst1_u8(dr + x, vrhadd_u8(top, bot));
                }
                for (; x < cw; ++x) {
                    const int px = std::min(pw - 2, x * 2);
                    dr[x] = uint8_t((int(r0[px]) + r0[px + 1] + r1[px] + r1[px + 1] + 2) >> 2);
                }
            }
        }
        // Build exposure-invariant 8-bit Census structural maps on all 4 levels.
        build_census_level(pyr.lv[0], 2, pool);
        build_census_level(pyr.lv[1], 2, pool);
        build_census_level(pyr.lv[2], 1, pool);
        build_census_level(pyr.lv[3], 1, pool);

        // 1/8-res RGB for flat-color chroma separation (e.g. green sleeve vs grey wall).
        const int cw = pyr.lv[3].w, ch = pyr.lv[3].h;
        pyr.rgb8.resize(size_t(cw) * size_t(ch) * 3);
        for (int cy = 0; cy < ch; ++cy) {
            const int y0 = cy * 8, y1 = std::min(h, y0 + 8);
            float* out = pyr.rgb8.data() + size_t(cy) * size_t(cw) * 3;
            for (int cx = 0; cx < cw; ++cx) {
                const int x0 = cx * 8, x1 = std::min(w, x0 + 8);
                float sr = 0.f, sg = 0.f, sb = 0.f;
                int cnt = 0;
                for (int y = y0; y < y1; y += 2) {
                    const float* row = src + size_t(y) * stride;
                    for (int x = x0; x < x1; x += 2) {
                        sr += row[x * 3 + 0]; sg += row[x * 3 + 1]; sb += row[x * 3 + 2];
                        ++cnt;
                    }
                }
                const float inv = 1.0f / float(std::max(1, cnt));
                out[cx * 3 + 0] = sr * inv;
                out[cx * 3 + 1] = sg * inv;
                out[cx * 3 + 2] = sb * inv;
            }
        }
    }

    // Exposure-invariant hybrid macro-block cost on L3 (1/8 res) with border-clipped overlap (>=50% area):
    // 0.45 Census Hamming + 0.25 Zero-Mean Luma + 0.20 Opponent Chroma + 0.10 Raw Luma.
    static float coarse_block_cost(const PyrLevel& rl, const PyrLevel& cl,
                                   const float* rrgb, const float* crgb,
                                   int x0, int y0, int bw, int bh, int dx, int dy, float limit) {
        const int cw = cl.w, ch = cl.h;
        const int i_lo = std::max(0, dx - x0);
        const int i_hi = std::min(bw, cw + dx - x0);
        const int j_lo = std::max(0, dy - y0);
        const int j_hi = std::min(bh, ch + dy - y0);
        const int ow = i_hi - i_lo, oh = j_hi - j_lo;
        const int n = ow * oh;
        if (ow <= 0 || oh <= 0 || n * 2 < bw * bh) return 1e9f;
        const float inv_n = 1.0f / float(n);
        int sum_c = 0, sum_r = 0;
        int cen_acc = 0;
        float chr_acc = 0.f;
        for (int j = j_lo; j < j_hi; ++j) {
            const int ry = y0 + j - dy, cy = y0 + j;
            const uint8_t* rl_row = rl.luma.data() + size_t(ry) * cw + (x0 - dx);
            const uint8_t* cl_row = cl.luma.data() + size_t(cy) * cw + x0;
            const uint8_t* rc_row = rl.census.data() + size_t(ry) * cw + (x0 - dx);
            const uint8_t* cc_row = cl.census.data() + size_t(cy) * cw + x0;
            const float* rr_row = rrgb + (size_t(ry) * cw + (x0 - dx)) * 3;
            const float* cr_row = crgb + (size_t(cy) * cw + x0) * 3;
            for (int i = i_lo; i < i_hi; ++i) {
                sum_r += rl_row[i];
                sum_c += cl_row[i];
                cen_acc += __builtin_popcount(unsigned(rc_row[i] ^ cc_row[i]));
                const float r_rg = rr_row[i * 3 + 0] - rr_row[i * 3 + 1];
                const float r_bg = rr_row[i * 3 + 2] - rr_row[i * 3 + 1];
                const float c_rg = cr_row[i * 3 + 0] - cr_row[i * 3 + 1];
                const float c_bg = cr_row[i * 3 + 2] - cr_row[i * 3 + 1];
                chr_acc += std::fabs(r_rg - c_rg) + std::fabs(r_bg - c_bg);
            }
        }
        const float cen_norm = float(cen_acc) * (inv_n * 0.125f);
        const float chr_norm = std::min(1.0f, chr_acc * (inv_n * 0.75f));
        const float pre = 0.45f * cen_norm + 0.20f * chr_norm;
        if (pre >= limit) return limit;
        const int mean_diff = (sum_r - sum_c) / n;
        int zm_acc = 0, raw_acc = 0;
        for (int j = j_lo; j < j_hi; ++j) {
            const uint8_t* rl_row = rl.luma.data() + size_t(y0 + j - dy) * cw + (x0 - dx);
            const uint8_t* cl_row = cl.luma.data() + size_t(y0 + j) * cw + x0;
            for (int i = i_lo; i < i_hi; ++i) {
                const int d = int(rl_row[i]) - int(cl_row[i]);
                raw_acc += std::abs(d);
                zm_acc += std::abs(d - mean_diff);
            }
        }
        const float zm_norm = float(zm_acc) * (inv_n / 255.0f);
        const float raw_norm = float(raw_acc) * (inv_n / 255.0f);
        return pre + 0.25f * zm_norm + 0.10f * raw_norm;
    }

    // Fast 8x8 patch cost (Census Hamming + Zero-Mean Luma + mild Raw Luma) at any pyramid level.
    static float patch8_cost(const PyrLevel& rl, const PyrLevel& cl,
                             int x0, int y0, int dx, int dy) {
        const int w = cl.w, h = cl.h;
        const int rx0 = x0 - dx, ry0 = y0 - dy;
        if (rx0 < 0 || ry0 < 0 || rx0 + 8 > w || ry0 + 8 > h || x0 + 8 > w || y0 + 8 > h)
            return 1e9f;
        uint32_t cen_sum = 0;
        uint16x8_t v_sum_r = vdupq_n_u16(0), v_sum_c = vdupq_n_u16(0);
        uint16x8_t v_raw = vdupq_n_u16(0);
        uint8_t rbuf[64], cbuf[64];
        for (int j = 0; j < 8; ++j) {
            const uint8_t* rl_p = rl.luma.data() + size_t(ry0 + j) * w + rx0;
            const uint8_t* cl_p = cl.luma.data() + size_t(y0 + j) * w + x0;
            const uint8_t* rc_p = rl.census.data() + size_t(ry0 + j) * w + rx0;
            const uint8_t* cc_p = cl.census.data() + size_t(y0 + j) * w + x0;
            const uint8x8_t vr = vld1_u8(rl_p);
            const uint8x8_t vc = vld1_u8(cl_p);
            vst1_u8(rbuf + j * 8, vr);
            vst1_u8(cbuf + j * 8, vc);
            v_sum_r = vaddw_u8(v_sum_r, vr);
            v_sum_c = vaddw_u8(v_sum_c, vc);
            v_raw = vaddw_u8(v_raw, vabd_u8(vr, vc));
            cen_sum += vaddlv_u8(vcnt_u8(veor_u8(vld1_u8(rc_p), vld1_u8(cc_p))));
        }
        const int mean_d = (int(vaddvq_u16(v_sum_r)) - int(vaddvq_u16(v_sum_c))) / 64;
        int zm_acc = 0;
        for (int i = 0; i < 64; ++i)
            zm_acc += std::abs(int(rbuf[i]) - int(cbuf[i]) - mean_d);
        const float cen_n = float(cen_sum) * (1.0f / 512.0f);
        const float zm_n = float(zm_acc) * (1.0f / (64.0f * 255.0f));
        const float raw_n = float(vaddvq_u16(v_raw)) * (1.0f / (64.0f * 255.0f));
        return 0.50f * cen_n + 0.35f * zm_n + 0.15f * raw_n;
    }

    static inline float sample_u8_bilin(const uint8_t* img, int w, int h, float x, float y) {
        const float cx = std::clamp(x, 0.f, float(w - 1));
        const float cy = std::clamp(y, 0.f, float(h - 1));
        const int ix0 = int(cx), iy0 = int(cy);
        const int ix1 = std::min(w - 1, ix0 + 1), iy1 = std::min(h - 1, iy0 + 1);
        const float fx = cx - float(ix0), fy = cy - float(iy0);
        const uint8_t* r0 = img + size_t(iy0) * w;
        const uint8_t* r1 = img + size_t(iy1) * w;
        const float top = float(r0[ix0]) + (float(r0[ix1]) - float(r0[ix0])) * fx;
        const float bot = float(r1[ix0]) + (float(r1[ix1]) - float(r1[ix0])) * fx;
        return top + (bot - top) * fy;
    }

    // Zero-Mean Inverse-Compositional Gauss-Newton (DIS Optical Flow) on an 8x8 patch.
    // Finds sub-pixel flow u=(ux,uy) minimizing sum((I_zm(p-u) - T_zm(p))^2).
    // Exposure/shadow invariant via patch mean subtraction; accepts update only if ZMLuma error drops.
    static void dis_refine_patch8(const PyrLevel& tpl, const PyrLevel& ref_lv,
                                  int x0, int y0, float& ux, float& uy,
                                  int iters, float max_drift) {
        const int w = tpl.w, h = tpl.h;
        if (x0 < 1 || y0 < 1 || x0 + 9 > w || y0 + 9 > h) return;
        const uint8_t* tp = tpl.luma.data();
        const uint8_t* rp = ref_lv.luma.data();
        float T[64], gx[64], gy[64];
        float mean_t = 0.f;
        for (int j = 0; j < 8; ++j) {
            const uint8_t* r_up = tp + size_t(y0 + j - 1) * w + x0;
            const uint8_t* r_md = tp + size_t(y0 + j) * w + x0;
            const uint8_t* r_dn = tp + size_t(y0 + j + 1) * w + x0;
            for (int i = 0; i < 8; ++i) {
                const int k = j * 8 + i;
                T[k] = float(r_md[i]);
                mean_t += T[k];
                gx[k] = 0.5f * (float(r_md[i + 1]) - float(r_md[i - 1]));
                gy[k] = 0.5f * (float(r_dn[i]) - float(r_up[i]));
            }
        }
        mean_t *= (1.0f / 64.0f);
        float hxx = 48.f, hxy = 0.f, hyy = 48.f; // Tikhonov damping keeps flat/1D patches rock-solid
        for (int k = 0; k < 64; ++k) {
            T[k] -= mean_t;
            hxx += gx[k] * gx[k];
            hxy += gx[k] * gy[k];
            hyy += gy[k] * gy[k];
        }
        const float det = hxx * hyy - hxy * hxy;
        if (det < 2600.f) return; // Truly flat patch: preserve parent/seed vector cleanly
        const float inv_det = 1.0f / det;

        const float init_x = ux, init_y = uy;
        float cur_x = ux, cur_y = uy;
        float best_x = ux, best_y = uy;
        float best_err = 1e30f;

        for (int it = 0; it <= iters; ++it) {
            if (float(x0) - cur_x < 0.f || float(y0) - cur_y < 0.f ||
                float(x0 + 7) - cur_x > float(w - 1) || float(y0 + 7) - cur_y > float(h - 1)) {
                break;
            }
            float W[64];
            float mean_w = 0.f;
            for (int j = 0; j < 8; ++j) {
                const float sy = float(y0 + j) - cur_y;
                const int iy0 = std::clamp(int(std::floor(sy)), 0, h - 1);
                const int iy1 = std::min(h - 1, iy0 + 1);
                const float fy = sy - float(iy0);
                const uint8_t* r0 = rp + size_t(iy0) * w;
                const uint8_t* r1 = rp + size_t(iy1) * w;
                for (int i = 0; i < 8; ++i) {
                    const float sx = float(x0 + i) - cur_x;
                    const int ix0 = std::clamp(int(std::floor(sx)), 0, w - 1);
                    const int ix1 = std::min(w - 1, ix0 + 1);
                    const float fx = sx - float(ix0);
                    const float top = float(r0[ix0]) + (float(r0[ix1]) - float(r0[ix0])) * fx;
                    const float bot = float(r1[ix0]) + (float(r1[ix1]) - float(r1[ix0])) * fx;
                    const float val = top + (bot - top) * fy;
                    W[j * 8 + i] = val;
                    mean_w += val;
                }
            }
            mean_w *= (1.0f / 64.0f);
            float bx = 0.f, by = 0.f, err2 = 0.f;
            for (int k = 0; k < 64; ++k) {
                const float d = (W[k] - mean_w) - T[k];
                err2 += d * d;
                bx += gx[k] * d;
                by += gy[k] * d;
            }
            if (err2 < best_err) {
                best_err = err2;
                best_x = cur_x;
                best_y = cur_y;
            }
            if (it == iters) break;
            const float dux = std::clamp((hyy * bx - hxy * by) * inv_det, -2.0f, 2.0f);
            const float duy = std::clamp((hxx * by - hxy * bx) * inv_det, -2.0f, 2.0f);
            cur_x = std::clamp(cur_x + dux, init_x - max_drift, init_x + max_drift);
            cur_y = std::clamp(cur_y + duy, init_y - max_drift, init_y + max_drift);
            if (dux * dux + duy * duy < 0.0025f) {
                best_x = cur_x;
                best_y = cur_y;
                break;
            }
        }
        ux = best_x;
        uy = best_y;
    }

    // Fit Framewarp-style 5-parameter LensModel (tx, ty, radial zoom z, roll r, perspective k)
    // across opposite symmetric pairs of valid coarse blocks.
    static LensModel fit_lens_model(const std::vector<CoarseBlock>& blks, int nx, int ny, int w, int h) {
        LensModel best{};
        const int n = nx * ny;
        if (n < 12 || int(blks.size()) != n) return best;
        const float inv_hw = 2.0f / float(std::max(1, w));
        const float cx_mid = 0.5f * float(w), cy_mid = 0.5f * float(h);
        auto block_uv = [&](int bx, int by, float& u, float& v) {
            const float cx = (float(bx) + 0.5f) * float(w) / float(nx);
            const float cy = (float(by) + 0.5f) * float(h) / float(ny);
            u = (cx - cx_mid) * inv_hw;
            v = (cy - cy_mid) * inv_hw;
        };

        int valid_cnt = 0;
        for (const auto& b : blks) if (b.valid) ++valid_cnt;
        if (valid_cnt < std::max(6, (n * 3) / 10)) return best;

        static constexpr float kVals[4] = {0.0f, 0.09f, 0.18f, 0.30f};
        for (int idx = 0; idx < n / 2; ++idx) {
            const int opp = n - 1 - idx;
            if (!blks[size_t(idx)].valid || !blks[size_t(opp)].valid) continue;
            float u, v;
            block_uv(idx % nx, idx / nx, u, v);
            const float d = u * u + v * v;
            if (d < 0.10f) continue;
            const auto& a = blks[size_t(idx)];
            const auto& b = blks[size_t(opp)];
            const float mx = 0.5f * (a.dx + b.dx), my = 0.5f * (a.dy + b.dy);
            const float ddx = 0.5f * (a.dx - b.dx), ddy = 0.5f * (a.dy - b.dy);
            const float z_cand = (u * ddx + v * ddy) / d;
            const float r_cand = (u * ddy - v * ddx) / d;
            for (float k : kVals) {
                const float q = k * (u * mx + v * my) / (1.0f + k * d);
                LensModel cand{mx - u * q, my - v * q, z_cand, r_cand, k, true, 0};
                int inl = 0;
                for (int t = 0; t < n; ++t) {
                    if (!blks[size_t(t)].valid) continue;
                    float ut, vt, pdx, pdy;
                    block_uv(t % nx, t / nx, ut, vt);
                    cand.eval(ut, vt, pdx, pdy);
                    const float ex = pdx - blks[size_t(t)].dx;
                    const float ey = pdy - blks[size_t(t)].dy;
                    const float speed = std::fabs(blks[size_t(t)].dx) + std::fabs(blks[size_t(t)].dy);
                    const float tol = 4.5f + 0.09f * speed;
                    if (ex * ex + ey * ey <= tol * tol) ++inl;
                }
                if (inl > best.inliers) {
                    cand.inliers = inl;
                    best = cand;
                }
            }
        }
        if (best.inliers < std::max(6, (valid_cnt * 45) / 100)) {
            best.valid = false;
            return best;
        }
        // Fast 1-step least-squares polish of (tx, ty, z, r) over all inliers holding k fixed.
        double s_tx = 0, s_ty = 0, s_z = 0, s_r = 0, s_d = 0;
        int cnt = 0;
        for (int t = 0; t < n; ++t) {
            if (!blks[size_t(t)].valid) continue;
            float ut, vt, pdx, pdy;
            block_uv(t % nx, t / nx, ut, vt);
            best.eval(ut, vt, pdx, pdy);
            const float ex = pdx - blks[size_t(t)].dx;
            const float ey = pdy - blks[size_t(t)].dy;
            const float speed = std::fabs(blks[size_t(t)].dx) + std::fabs(blks[size_t(t)].dy);
            const float tol = 4.5f + 0.09f * speed;
            if (ex * ex + ey * ey <= tol * tol) {
                const float persp = best.k * (ut * best.tx + vt * best.ty);
                const float rx = blks[size_t(t)].dx - ut * persp;
                const float ry = blks[size_t(t)].dy - vt * persp;
                s_tx += rx - (ut * best.z - vt * best.r);
                s_ty += ry - (vt * best.z + ut * best.r);
                ++cnt;
            }
        }
        if (cnt >= 6) {
            best.tx = float(s_tx / double(cnt));
            best.ty = float(s_ty / double(cnt));
            for (int t = 0; t < n; ++t) {
                if (!blks[size_t(t)].valid) continue;
                float ut, vt, pdx, pdy;
                block_uv(t % nx, t / nx, ut, vt);
                best.eval(ut, vt, pdx, pdy);
                const float ex = pdx - blks[size_t(t)].dx;
                const float ey = pdy - blks[size_t(t)].dy;
                const float speed = std::fabs(blks[size_t(t)].dx) + std::fabs(blks[size_t(t)].dy);
                const float tol = 4.5f + 0.09f * speed;
                if (ex * ex + ey * ey <= tol * tol) {
                    const float persp = best.k * (ut * best.tx + vt * best.ty);
                    const float ox = blks[size_t(t)].dx - best.tx - ut * persp;
                    const float oy = blks[size_t(t)].dy - best.ty - vt * persp;
                    s_z += double(ut) * ox + double(vt) * oy;
                    s_r += double(ut) * oy - double(vt) * ox;
                    s_d += double(ut) * ut + double(vt) * vt;
                }
            }
            if (s_d > 0.25) {
                best.z = float(s_z / s_d);
                best.r = float(s_r / s_d);
            }
        }
        return best;
    }

public:
    struct ExternalSeed {
        float dx[15]{};
        float dy[15]{};
        uint32_t valid_mask = 0;
    };

    struct CoarseSummary {
        bool coherent = false;
        bool has_parallax = false;
        bool has_lens_motion = false;
        int median_dx = 0, median_dy = 0;
        int good_blocks = 0, total_blocks = 0;
        float mean_sad = 1e9f;
        float lens_z = 0.f, lens_r = 0.f;
    };

    // ~3 us sparse check for stationary-camera fast-moving foreground objects or subtle zoom/roll
    // that single-global alignment missed (so build_multilayer triggers even when global dx=dy=0).
    static bool has_local_mismatch(const std::vector<float>& ref, ProxyView cur,
                                   int w, int h, int dx, int dy) {
        if (w < 192 || h < 128 || ref.size() != size_t(w) * h * 3 || cur.size() != ref.size())
            return false;
        const int stride = w * 3;
        const int sx = std::max(8, w / 20), sy = std::max(8, h / 12);
        int total = 0, bad = 0;
        for (int y = sy; y < h - sy; y += sy) {
            const int ry = y - dy;
            if (ry < 0 || ry >= h) continue;
            const float* cr = cur.data() + size_t(y) * stride;
            const float* rr = ref.data() + size_t(ry) * stride;
            for (int x = sx; x < w - sx; x += sx) {
                const int rx = x - dx;
                if (rx < 0 || rx >= w) continue;
                ++total;
                const float d = std::fabs(cr[x * 3 + 0] - rr[rx * 3 + 0]) +
                                std::fabs(cr[x * 3 + 1] - rr[rx * 3 + 1]) +
                                std::fabs(cr[x * 3 + 2] - rr[rx * 3 + 2]);
                if (d > 0.22f) ++bad;
            }
        }
        return total >= 40 && (bad * 100 >= total * 6);
    }

    // SOTA multi-scale Census+ZeroMean coarse motion + Framewarp Lens fit + Temporal Velocity Seeding.
    // Separates 3D strafe parallax, radial zoom/roll, exposure shifts, and stationary-camera fast
    // objects from true scene cuts (which score 0 good blocks) and seeds the 4-level DIS pyramid.
    CoarseSummary estimate_coarse(const std::vector<float>& ref, ProxyView cur,
                                  int w, int h, int global_dx, int global_dy,
                                  returnal_fast::ThreadPool& pool,
                                  double key_ms = 0.0, double target_ms = 0.0,
                                  const ExternalSeed* ext_seed = nullptr,
                                  uint64_t ref_seq = 0) {
        CoarseSummary out{};
        lens_ = {};
        if (w < 192 || h < 128 || ref.size() != size_t(w) * h * 3 || cur.size() != ref.size())
            return out;
        if (ref_seq != 0 && ref_pyr_.seq != 0 && ref_seq < ref_pyr_.seq) {
            ref_pyr_.seq = 0;
        }
        build_pyramid(ref.data(), w, h, ref_pyr_, pool, ref_seq);
        build_pyramid(cur.data(), w, h, cur_pyr_, pool, 0);

        const auto& rl3 = ref_pyr_.lv[3];
        const auto& cl3 = cur_pyr_.lv[3];
        const int cw = cl3.w, ch = cl3.h;
        const int nx = std::clamp(cw / 8, 4, 10);
        const int ny = std::clamp(ch / 9, 3, 5);
        coarse_nx_ = nx;
        coarse_ny_ = ny;
        coarse_blocks_.assign(size_t(nx) * size_t(ny), {});
        const int rx = std::clamp(cw / 5, 6, 16);
        const int ry = std::clamp(ch / 9, 3, 6);

        // Temporal velocity warm-start scale from previous display frame (if continuous).
        const bool have_temp = (prev_w_ == w && prev_h_ == h && prev_nx_ == nx && prev_ny_ == ny &&
                                int(prev_coarse_.size()) == nx * ny &&
                                target_ms > prev_target_ms_ && (target_ms - prev_target_ms_) < 150.0);
        float temp_scale = 1.0f;
        if (have_temp) {
            if (key_ms > 0.0 && key_ms == prev_key_ms_ && prev_target_ms_ > prev_key_ms_) {
                temp_scale = std::clamp(float((target_ms - key_ms) / (prev_target_ms_ - prev_key_ms_)), 0.5f, 2.5f);
            } else if (key_ms > 0.0 && prev_target_ms_ > prev_key_ms_) {
                temp_scale = std::clamp(float((target_ms - key_ms) / std::max(10.0, prev_target_ms_ - prev_key_ms_)), 0.25f, 1.5f);
            }
        }

        const float* r8 = ref_pyr_.rgb8.data();
        const float* c8 = cur_pyr_.rgb8.data();
        const int gdx8 = int(std::lround(float(global_dx) / 8.0f));
        const int gdy8 = int(std::lround(float(global_dy) / 8.0f));

        pool.parallel_for([&](int band, int bands) {
            for (int idx = band; idx < nx * ny; idx += bands) {
                const int bx = idx % nx, by = idx / nx;
                const int x0 = (bx * cw) / nx, x1 = ((bx + 1) * cw) / nx;
                const int y0 = (by * ch) / ny, y1 = ((by + 1) * ch) / ny;
                const int bw = x1 - x0, bh = y1 - y0;
                const float s0 = coarse_block_cost(rl3, cl3, r8, c8, x0, y0, bw, bh, 0, 0, 1e9f);
                float best_obj = s0;
                float best_cost = s0;
                int bdx = 0, bdy = 0;

                auto try_shift = [&](int dx, int dy) {
                    const float pen = 0.0005f * float(std::abs(dx) + std::abs(dy));
                    const float lim = best_obj - pen;
                    if (lim <= 0.f) return;
                    const float sc = coarse_block_cost(rl3, cl3, r8, c8, x0, y0, bw, bh, dx, dy, lim);
                    if (sc + pen < best_obj) {
                        best_obj = sc + pen;
                        best_cost = sc;
                        bdx = dx;
                        bdy = dy;
                    }
                };

                // Try high-probability seeds first (global, temporal extrapolation, reversal, Framewarp 5x3 seed)
                // so early-exit pruning speeds up the full grid scan and extends reach on fast strafes.
                if (gdx8 || gdy8) try_shift(gdx8, gdy8);
                if (have_temp && prev_coarse_[size_t(idx)].valid) {
                    const int tdx = int(std::lround(prev_coarse_[size_t(idx)].dx * temp_scale / 8.0f));
                    const int tdy = int(std::lround(prev_coarse_[size_t(idx)].dy * temp_scale / 8.0f));
                    try_shift(tdx, tdy);
                    try_shift(-tdx, -tdy); // Instant reversal seed
                    for (int oy = -1; oy <= 1; ++oy)
                        for (int ox = -1; ox <= 1; ++ox)
                            if (ox || oy) try_shift(tdx + ox, tdy + oy);
                }
                if (ext_seed && ext_seed->valid_mask) {
                    const int fx = std::clamp((bx * 5) / nx, 0, 4);
                    const int fy = std::clamp((by * 3) / ny, 0, 2);
                    const int fidx = fy * 5 + fx;
                    if (ext_seed->valid_mask & (1u << fidx)) {
                        try_shift(int(std::lround(ext_seed->dx[fidx] / 8.0f)),
                                  int(std::lround(ext_seed->dy[fidx] / 8.0f)));
                    }
                }

                // 2-step coarse grid scan (stride-2 sweep + local +-1 refinement -> 3x faster, same global minimum).
                int s2_x = bdx, s2_y = bdy;
                float s2_obj = best_obj;
                for (int dy = -ry; dy <= ry; dy += 2) {
                    for (int dx = -rx; dx <= rx; dx += 2) {
                        if (!dx && !dy) continue;
                        const float pen = 0.0005f * float(std::abs(dx) + std::abs(dy));
                        const float lim = best_obj - pen;
                        if (lim <= 0.f) continue;
                        const float sc = coarse_block_cost(rl3, cl3, r8, c8, x0, y0, bw, bh, dx, dy, lim);
                        if (sc + pen < best_obj) {
                            s2_x = bdx; s2_y = bdy; s2_obj = best_obj;
                            best_obj = sc + pen; best_cost = sc; bdx = dx; bdy = dy;
                        } else if (sc + pen < s2_obj) {
                            s2_obj = sc + pen; s2_x = dx; s2_y = dy;
                        }
                    }
                }
                // Also scan inner +-3 ring densely (captures small rolls/zooms cleanly without stride-2 skipping).
                for (int dy = -std::min(3, ry); dy <= std::min(3, ry); ++dy)
                    for (int dx = -std::min(3, rx); dx <= std::min(3, rx); ++dx)
                        if ((dx & 1) || (dy & 1)) try_shift(dx, dy);
                const int c1x = bdx, c1y = bdy;
                for (int oy = -1; oy <= 1; ++oy)
                    for (int ox = -1; ox <= 1; ++ox)
                        if (ox || oy) try_shift(c1x + ox, c1y + oy);
                if (std::abs(s2_x - c1x) + std::abs(s2_y - c1y) >= 3) {
                    for (int oy = -1; oy <= 1; ++oy)
                        for (int ox = -1; ox <= 1; ++ox)
                            if (ox || oy) try_shift(s2_x + ox, s2_y + oy);
                }
                auto& blk = coarse_blocks_[size_t(idx)];
                blk.dx = float(bdx * 8);
                blk.dy = float(bdy * 8);
                blk.cost = best_cost;
                blk.cost0 = s0;
                blk.valid = (best_cost < 0.20f) && (best_cost < 0.72f * s0 || s0 < 0.11f);
            }
        });

        // Spatial cleanup: rescue isolated mismatched/repetitive blocks from valid 3x3 neighbors.
        std::vector<CoarseBlock> cleaned = coarse_blocks_;
        for (int by = 0; by < ny; ++by) {
            for (int bx = 0; bx < nx; ++bx) {
                const size_t idx = size_t(by) * size_t(nx) + size_t(bx);
                const auto& self = coarse_blocks_[idx];
                const int x0 = (bx * cw) / nx, x1 = ((bx + 1) * cw) / nx;
                const int y0 = (by * ch) / ny, y1 = ((by + 1) * ch) / ny;
                const int bw = x1 - x0, bh = y1 - y0;
                int n_opp = 0, n_valid = 0;
                float best_ndx = self.dx, best_ndy = self.dy;
                float best_ncost = self.cost;
                for (int oy = -1; oy <= 1; ++oy) {
                    const int nyi = by + oy;
                    if (nyi < 0 || nyi >= ny) continue;
                    for (int ox = -1; ox <= 1; ++ox) {
                        if (!ox && !oy) continue;
                        const int nxi = bx + ox;
                        if (nxi < 0 || nxi >= nx) continue;
                        const auto& nb = coarse_blocks_[size_t(nyi) * size_t(nx) + size_t(nxi)];
                        if (!nb.valid) continue;
                        ++n_valid;
                        if (self.dx * nb.dx < 0.f && std::fabs(self.dx - nb.dx) >= 32.f) ++n_opp;
                        const int cdx = int(std::lround(nb.dx / 8.0f)), cdy = int(std::lround(nb.dy / 8.0f));
                        const float sc = coarse_block_cost(rl3, cl3, r8, c8, x0, y0, bw, bh, cdx, cdy, 1e9f);
                        if (sc < best_ncost * 1.15f && (!self.valid || n_opp > 0)) {
                            best_ncost = sc;
                            best_ndx = nb.dx;
                            best_ndy = nb.dy;
                        }
                    }
                }
                if ((!self.valid || (n_valid >= 2 && n_opp == n_valid)) && best_ncost < 0.24f) {
                    cleaned[idx].dx = best_ndx;
                    cleaned[idx].dy = best_ndy;
                    cleaned[idx].cost = best_ncost;
                    cleaned[idx].valid = (best_ncost < 0.20f);
                }
            }
        }
        coarse_blocks_.swap(cleaned);

        // Quick 1/4-res (+-2 L2 pixels = +-8 L0 cells) sub-coarse refine on valid blocks for crisp Lens fit!
        const auto& rl2 = ref_pyr_.lv[2];
        const auto& cl2 = cur_pyr_.lv[2];
        for (int idx = 0; idx < nx * ny; ++idx) {
            auto& blk = coarse_blocks_[size_t(idx)];
            if (!blk.valid) continue;
            const int bx = idx % nx, by = idx / nx;
            const int px = std::clamp(((bx * cl2.w) / nx + ((bx + 1) * cl2.w) / nx) / 2 - 4, 1, cl2.w - 9);
            const int py = std::clamp(((by * cl2.h) / ny + ((by + 1) * cl2.h) / ny) / 2 - 4, 1, cl2.h - 9);
            int bdx2 = int(std::lround(blk.dx * 0.25f));
            int bdy2 = int(std::lround(blk.dy * 0.25f));
            float bc = patch8_cost(rl2, cl2, px, py, bdx2, bdy2);
            const int bx0 = bdx2, by0 = bdy2;
            for (int oy = -1; oy <= 1; ++oy) {
                for (int ox = -1; ox <= 1; ++ox) {
                    if (!ox && !oy) continue;
                    const float c = patch8_cost(rl2, cl2, px, py, bx0 + ox, by0 + oy);
                    if (c < bc) { bc = c; bdx2 = bx0 + ox; bdy2 = by0 + oy; }
                }
            }
            float fdx2 = float(bdx2), fdy2 = float(bdy2);
            dis_refine_patch8(cl2, rl2, px, py, fdx2, fdy2, 2, 1.5f);
            blk.dx = fdx2 * 4.0f;
            blk.dy = fdy2 * 4.0f;
        }

        // Fit 5-parameter Framewarp Lens model (tx, ty, radial zoom z, roll r, perspective k).
        lens_ = fit_lens_model(coarse_blocks_, nx, ny, w, h);
        out.lens_z = lens_.valid ? lens_.z : 0.f;
        out.lens_r = lens_.valid ? lens_.r : 0.f;

        const int bx_lo = (nx >= 6) ? 1 : 0;
        const int bx_hi = (nx >= 6) ? (nx - 1) : nx;
        double sum_c = 0.0, sum_c0 = 0.0;
        std::vector<int> vdx, vdy;
        int far_from_global = 0;
        for (int by = 0; by < ny; ++by) {
            for (int bx = bx_lo; bx < bx_hi; ++bx) {
                const auto& blk = coarse_blocks_[size_t(by) * size_t(nx) + size_t(bx)];
                sum_c += blk.cost;
                sum_c0 += blk.cost0;
                ++out.total_blocks;
                if (blk.cost < 0.195f && (blk.cost < 0.70f * blk.cost0 || blk.cost0 < 0.11f)) {
                    ++out.good_blocks;
                    vdx.push_back(int(std::lround(blk.dx)));
                    vdy.push_back(int(std::lround(blk.dy)));
                    if (std::fabs(blk.dx - float(global_dx)) > 8.0f || std::fabs(blk.dy - float(global_dy)) > 8.0f)
                        ++far_from_global;
                }
            }
        }
        if (out.total_blocks <= 0) return out;
        out.mean_sad = float(sum_c / double(out.total_blocks));
        const float mean_c0 = float(sum_c0 / double(out.total_blocks));
        out.coherent = (out.good_blocks * 100 >= out.total_blocks * 28) &&
                       (out.mean_sad < 0.25f) &&
                       (out.mean_sad < 0.74f * mean_c0 || mean_c0 < 0.12f);
        if (!vdx.empty()) {
            std::nth_element(vdx.begin(), vdx.begin() + vdx.size() / 2, vdx.end());
            std::nth_element(vdy.begin(), vdy.begin() + vdy.size() / 2, vdy.end());
            out.median_dx = vdx[vdx.size() / 2];
            out.median_dy = vdy[vdy.size() / 2];
        }
        const float lens_edge_disp = lens_.valid
            ? (std::fabs(lens_.z) + std::fabs(lens_.r) + std::fabs(lens_.k) * (std::fabs(lens_.tx) + std::fabs(lens_.ty)))
            : 0.f;
        out.has_lens_motion = out.coherent && lens_.valid && (lens_edge_disp >= 3.5f);
        out.has_parallax = out.coherent && (far_from_global >= 2 || out.has_lens_motion);

        // Save temporal coarse velocity cache for the next display frame (cleared on hard cuts!).
        if (out.coherent) {
            prev_coarse_ = coarse_blocks_;
            prev_nx_ = nx; prev_ny_ = ny; prev_w_ = w; prev_h_ = h;
            prev_key_ms_ = key_ms; prev_target_ms_ = target_ms;
        } else {
            prev_coarse_.clear();
            prev_nx_ = prev_ny_ = 0;
        }
        return out;
    }

    // SOTA 4-level Continuous DIS-Census Optical Flow + Framewarp Lens + Forward-Backward Consistency:
    //   1. Level 2 (1/4): 20x12 patches initialized from {coarse macros, Lens(u,v), Lens*depth_scale,
    //      global, zero} + Zero-Mean DIS Gauss-Newton sub-pixel refinement (exposure-invariant!).
    //   2. Level 1 (1/2): 40x23 patches propagated from L2 + 4 neighbors + Lens + DIS refinement.
    //   3. Reverse Pass at Level 1 (ref->cur): splats -u_L1 onto ref grid + DIS refinement for
    //      true geometric Forward-Backward occlusion & false-match rejection!
    //   4. Level 0 (1/1): 8x8-cell (80x45 @ 640x360) fine flow grid with FB-consistency gating,
    //      Zero-Mean DIS sub-pixel refinement, and 3x3 outlier suppression.
    //   5. Smooth per-pixel warp: bilinear flow interpolation inside smooth/zooming/rolling surfaces
    //      and 5-tap cross-verified Census+RGB 2-layer selection across >=6c depth discontinuities.
    bool build_multilayer(const std::vector<float>& ref, const std::vector<float>& delta,
                          ProxyView cur, int w, int h, int global_dx, int global_dy,
                          returnal_fast::ThreadPool& pool, uint64_t ref_seq = 0,
                          const hexen::flow_steps::ChainField* chain = nullptr) {
        blocks_ = traced_ = 0;
        if (w < 64 || h < 64 || ref.size() != size_t(w) * h * 3 || delta.size() != ref.size() ||
            cur.size() != ref.size() || coarse_blocks_.empty())
            return false;
        const bool have_chain = (chain != nullptr && !chain->empty() &&
                                 chain->width == w && chain->height == h &&
                                 chain->cols == (w + 7) / 8 && chain->rows == (h + 7) / 8);
        if (ref_seq != 0 && ref_pyr_.seq != 0 && ref_seq < ref_pyr_.seq) {
            ref_pyr_.seq = 0;
        }
        if (ref_pyr_.w != w || ref_pyr_.h != h || (ref_seq != 0 && ref_pyr_.seq != ref_seq)) {
            build_pyramid(ref.data(), w, h, ref_pyr_, pool, ref_seq);
        }
        if (cur_pyr_.w != w || cur_pyr_.h != h) {
            build_pyramid(cur.data(), w, h, cur_pyr_, pool, 0);
        }

        const int stride = 3 * w;
        const int strip_rows = (h + tile - 1) / tile;
        strips_.assign(size_t(strip_rows), {});
        proxy_.resize(ref.size());
        edit_.resize(ref.size());

        const float inv_hw = 2.0f / float(std::max(1, w));
        const float cx_mid = 0.5f * float(w), cy_mid = 0.5f * float(h);
        auto eval_lens_at = [&](float x0_full, float y0_full, float& ldx, float& ldy) -> bool {
            if (!lens_.valid) return false;
            const float u = (x0_full - cx_mid) * inv_hw;
            const float v = (y0_full - cy_mid) * inv_hw;
            lens_.eval(u, v, ldx, ldy);
            return true;
        };

        // --- Stage A: Level 2 (1/4 res, 8x8 patches -> 32x32 L0 stride) ---
        const auto& rl2 = ref_pyr_.lv[2];
        const auto& cl2 = cur_pyr_.lv[2];
        const int c2 = (cl2.w + 7) / 8, r2 = (cl2.h + 7) / 8;
        flow2_.assign(size_t(r2) * size_t(c2), {});
        pool.parallel_for([&](int band, int bands) {
            for (int ty = band; ty < r2; ty += bands) {
                const int py = std::min(ty * 8, std::max(0, cl2.h - 8));
                const int by = std::clamp((py + 4) * coarse_ny_ / std::max(1, cl2.h), 0, coarse_ny_ - 1);
                for (int tx = 0; tx < c2; ++tx) {
                    const int px = std::min(tx * 8, std::max(0, cl2.w - 8));
                    const int bx = std::clamp((px + 4) * coarse_nx_ / std::max(1, cl2.w), 0, coarse_nx_ - 1);
                    float sdx[16], sdy[16];
                    int ns = 0;
                    auto add_s = [&](float dx_l0, float dy_l0) {
                        if (ns >= 16) return;
                        const float x2 = dx_l0 * 0.25f, y2 = dy_l0 * 0.25f;
                        for (int k = 0; k < ns; ++k)
                            if (std::fabs(sdx[k] - x2) + std::fabs(sdy[k] - y2) <= 0.75f) return;
                        sdx[ns] = x2; sdy[ns] = y2; ++ns;
                    };
                    if (have_chain) {
                        const int cx0 = std::min(chain->cols - 1, tx * 4);
                        const int cy0 = std::min(chain->rows - 1, ty * 4);
                        const int cx1 = std::min(chain->cols - 1, tx * 4 + 3);
                        const int cy1 = std::min(chain->rows - 1, ty * 4 + 3);
                        const int cmx = (cx0 + cx1) / 2, cmy = (cy0 + cy1) / 2;
                        const size_t cmi = size_t(cmy) * size_t(chain->cols) + size_t(cmx);
                        if (chain->valid[cmi]) add_s(chain->dx[cmi], chain->dy[cmi]);
                        float best_dev = 2.0f, alt_x = 0.f, alt_y = 0.f;
                        bool has_alt = false;
                        for (int cy = cy0; cy <= cy1; ++cy) {
                            for (int cx = cx0; cx <= cx1; ++cx) {
                                const size_t ci = size_t(cy) * size_t(chain->cols) + size_t(cx);
                                if (!chain->valid[ci]) continue;
                                const float dev = std::fabs(chain->dx[ci] - float(global_dx)) +
                                                  std::fabs(chain->dy[ci] - float(global_dy));
                                if (dev > best_dev) {
                                    best_dev = dev;
                                    alt_x = chain->dx[ci];
                                    alt_y = chain->dy[ci];
                                    has_alt = true;
                                }
                            }
                        }
                        if (has_alt) add_s(alt_x, alt_y);
                    }
                    const auto& cb = coarse_blocks_[size_t(by) * size_t(coarse_nx_) + size_t(bx)];
                    if (cb.valid) add_s(cb.dx, cb.dy);
                    float ldx = 0.f, ldy = 0.f;
                    if (eval_lens_at(float(px * 4 + 16), float(py * 4 + 16), ldx, ldy)) {
                        add_s(ldx, ldy);
                        if (cb.valid) {
                            const float sc = lens_.depth_scale((float(px * 4 + 16) - cx_mid) * inv_hw,
                                                               (float(py * 4 + 16) - cy_mid) * inv_hw, cb.dx, cb.dy);
                            if (sc > 0.f) add_s(ldx * sc, ldy * sc);
                        }
                    }
                    add_s(float(global_dx), float(global_dy));
                    add_s(0.f, 0.f);
                    static constexpr int n8[8][2] = {{-1,0},{1,0},{0,-1},{0,1},{-1,-1},{1,-1},{-1,1},{1,1}};
                    for (const auto& o : n8) {
                        const int nbx = bx + o[0], nby = by + o[1];
                        if (nbx >= 0 && nbx < coarse_nx_ && nby >= 0 && nby < coarse_ny_) {
                            const auto& nb = coarse_blocks_[size_t(nby) * size_t(coarse_nx_) + size_t(nbx)];
                            if (nb.valid) add_s(nb.dx, nb.dy);
                        }
                    }
                    float best_c = 1e9f, best_x = float(global_dx) * 0.25f, best_y = float(global_dy) * 0.25f;
                    for (int k = 0; k < ns; ++k) {
                        const int ix = int(std::lround(sdx[k])), iy = int(std::lround(sdy[k]));
                        const float c = patch8_cost(rl2, cl2, px, py, ix, iy);
                        if (c < best_c) { best_c = c; best_x = sdx[k]; best_y = sdy[k]; }
                        if (c > 0.08f) {
                            // +-2 L2 cross (+-8 L0 cells) prevents coarse quantization from missing sharp edges
                            static constexpr int cr[4][2] = {{-2,0},{2,0},{0,-2},{0,2}};
                            for (const auto& o : cr) {
                                const float cp = patch8_cost(rl2, cl2, px, py, ix + o[0], iy + o[1]) + 0.008f;
                                if (cp < best_c) { best_c = cp; best_x = float(ix + o[0]); best_y = float(iy + o[1]); }
                            }
                        }
                    }
                    if (best_c < 1e8f) dis_refine_patch8(cl2, rl2, px, py, best_x, best_y, 3, 2.5f);
                    const float fc = patch8_cost(rl2, cl2, px, py, int(std::lround(best_x)), int(std::lround(best_y)));
                    flow2_[size_t(ty) * size_t(c2) + size_t(tx)] = {best_x, best_y, fc, uint8_t(fc < 0.22f ? 1 : 2), 0};
                }
            }
        });

        // --- Stage B: Level 1 (1/2 res, 8x8 patches -> 16x16 L0 stride) ---
        const auto& rl1 = ref_pyr_.lv[1];
        const auto& cl1 = cur_pyr_.lv[1];
        const int c1 = (cl1.w + 7) / 8, r1 = (cl1.h + 7) / 8;
        flow1_.assign(size_t(r1) * size_t(c1), {});
        pool.parallel_for([&](int band, int bands) {
            for (int ty = band; ty < r1; ty += bands) {
                const int py = std::min(ty * 8, std::max(0, cl1.h - 8));
                const int p2y = std::clamp(ty / 2, 0, r2 - 1);
                for (int tx = 0; tx < c1; ++tx) {
                    const int px = std::min(tx * 8, std::max(0, cl1.w - 8));
                    const int p2x = std::clamp(tx / 2, 0, c2 - 1);
                    float sdx[12], sdy[12];
                    int ns = 0;
                    auto add_s = [&](float x1, float y1) {
                        if (ns >= 12) return;
                        for (int k = 0; k < ns; ++k)
                            if (std::fabs(sdx[k] - x1) + std::fabs(sdy[k] - y1) <= 0.75f) return;
                        sdx[ns] = x1; sdy[ns] = y1; ++ns;
                    };
                    if (have_chain) {
                        for (int oy = 0; oy < 2; ++oy) {
                            const int cy = std::min(chain->rows - 1, ty * 2 + oy);
                            for (int ox = 0; ox < 2; ++ox) {
                                const int cx = std::min(chain->cols - 1, tx * 2 + ox);
                                const size_t ci = size_t(cy) * size_t(chain->cols) + size_t(cx);
                                if (chain->valid[ci]) add_s(chain->dx[ci] * 0.5f, chain->dy[ci] * 0.5f);
                            }
                        }
                    }
                    const auto& par = flow2_[size_t(p2y) * size_t(c2) + size_t(p2x)];
                    add_s(par.vx * 2.0f, par.vy * 2.0f);
                    float ldx = 0.f, ldy = 0.f;
                    if (eval_lens_at(float(px * 2 + 8), float(py * 2 + 8), ldx, ldy))
                        add_s(ldx * 0.5f, ldy * 0.5f);
                    static constexpr int n4[4][2] = {{-1,0},{1,0},{0,-1},{0,1}};
                    for (const auto& o : n4) {
                        const int nx2 = p2x + o[0], ny2 = p2y + o[1];
                        if (nx2 >= 0 && nx2 < c2 && ny2 >= 0 && ny2 < r2) {
                            const auto& nb = flow2_[size_t(ny2) * size_t(c2) + size_t(nx2)];
                            add_s(nb.vx * 2.0f, nb.vy * 2.0f);
                        }
                    }
                    add_s(float(global_dx) * 0.5f, float(global_dy) * 0.5f);
                    add_s(0.f, 0.f);

                    float best_c = 1e9f, best_x = sdx[0], best_y = sdy[0];
                    for (int k = 0; k < ns; ++k) {
                        const float c = patch8_cost(rl1, cl1, px, py, int(std::lround(sdx[k])), int(std::lround(sdy[k])));
                        if (c < best_c) { best_c = c; best_x = sdx[k]; best_y = sdy[k]; }
                    }
                    if (best_c < 1e8f) dis_refine_patch8(cl1, rl1, px, py, best_x, best_y, 3, 2.5f);
                    const float fc = patch8_cost(rl1, cl1, px, py, int(std::lround(best_x)), int(std::lround(best_y)));
                    flow1_[size_t(ty) * size_t(c1) + size_t(tx)] = {best_x, best_y, fc, uint8_t(fc < 0.22f ? 1 : 2), 0};
                }
            }
        });

        // --- Stage C: Fast Reverse Forward-Backward Pass at Level 1 (ref -> cur) ---
        // Splat -u_L1 onto ref's 40x23 grid (z-buffer lowest cost), then refine 2 DIS iters
        // in reverse so every cur tile can verify geometric round-trip consistency!
        bwd1_.assign(size_t(r1) * size_t(c1), {float(-global_dx) * 0.5f, float(-global_dy) * 0.5f, 1e9f, 0, 0});
        for (int ty = 0; ty < r1; ++ty) {
            for (int tx = 0; tx < c1; ++tx) {
                const auto& f = flow1_[size_t(ty) * size_t(c1) + size_t(tx)];
                if (f.state != 1 || f.cost > 0.16f) continue;
                const int rx = int(std::lround(float(tx * 8) - f.vx)) / 8;
                const int ry = int(std::lround(float(ty * 8) - f.vy)) / 8;
                if (rx >= 0 && rx < c1 && ry >= 0 && ry < r1) {
                    auto& dst = bwd1_[size_t(ry) * size_t(c1) + size_t(rx)];
                    if (f.cost < dst.cost) {
                        dst.vx = -f.vx; dst.vy = -f.vy; dst.cost = f.cost; dst.state = 1;
                    }
                }
            }
        }
        const std::vector<FlowCell> bwd_init = bwd1_;
        pool.parallel_for([&](int band, int bands) {
            for (int ty = band; ty < r1; ty += bands) {
                const int py = std::min(ty * 8, std::max(0, rl1.h - 8));
                for (int tx = 0; tx < c1; ++tx) {
                    const int px = std::min(tx * 8, std::max(0, rl1.w - 8));
                    const auto& b0 = bwd_init[size_t(ty) * size_t(c1) + size_t(tx)];
                    float bx = b0.vx, by = b0.vy;
                    float bc = (b0.state == 1) ? patch8_cost(cl1, rl1, px, py, int(std::lround(bx)), int(std::lround(by))) : 1e9f;
                    // Test un-splatted or weak tiles against valid 3x3 splatted neighbors + (-global) + (0,0)
                    if (b0.state == 0 || bc > 0.09f) {
                        auto test_b = [&](float txv, float tyv) {
                            const float c = patch8_cost(cl1, rl1, px, py, int(std::lround(txv)), int(std::lround(tyv)));
                            if (c < bc) { bc = c; bx = txv; by = tyv; }
                        };
                        test_b(float(-global_dx) * 0.5f, float(-global_dy) * 0.5f);
                        test_b(0.f, 0.f);
                        for (int oy = -1; oy <= 1; ++oy) {
                            const int ny = ty + oy;
                            if (ny < 0 || ny >= r1) continue;
                            for (int ox = -1; ox <= 1; ++ox) {
                                if (!ox && !oy) continue;
                                const int nx = tx + ox;
                                if (nx < 0 || nx >= c1) continue;
                                const auto& nb = bwd_init[size_t(ny) * size_t(c1) + size_t(nx)];
                                if (nb.state == 1) test_b(nb.vx, nb.vy);
                            }
                        }
                    }
                    if (bc < 1e8f) dis_refine_patch8(rl1, cl1, px, py, bx, by, 2, 2.0f);
                    const float fc = patch8_cost(cl1, rl1, px, py, int(std::lround(bx)), int(std::lround(by)));
                    auto& b = bwd1_[size_t(ty) * size_t(c1) + size_t(tx)];
                    b.vx = bx; b.vy = by; b.cost = fc; b.state = (fc < 0.18f) ? 1 : 0;
                }
            }
        });

        auto fb_error_l0 = [&](float px, float py, float vx, float vy) -> float {
            const float qx = (px - vx) * 0.5f;
            const float qy = (py - vy) * 0.5f;
            if (qx < -1.f || qy < -1.f || qx > float(rl1.w) || qy > float(rl1.h)) return 100.f;
            const float gx = std::clamp(qx * 0.125f - 0.5f, 0.f, float(c1 - 1));
            const float gy = std::clamp(qy * 0.125f - 0.5f, 0.f, float(r1 - 1));
            const int x0 = int(gx), y0 = int(gy);
            const int x1 = std::min(c1 - 1, x0 + 1), y1 = std::min(r1 - 1, y0 + 1);
            // Nearest-layer lookup (avoids smearing backward flow across foreground boundaries)
            const auto& b00 = bwd1_[size_t(y0) * c1 + x0];
            const auto& b01 = bwd1_[size_t(y0) * c1 + x1];
            const auto& b10 = bwd1_[size_t(y1) * c1 + x0];
            const auto& b11 = bwd1_[size_t(y1) * c1 + x1];
            auto err_of = [&](const FlowCell& b) -> float {
                if (b.state == 0) return 50.f;
                return std::fabs(vx + b.vx * 2.0f) + std::fabs(vy + b.vy * 2.0f);
            };
            return std::min({err_of(b00), err_of(b01), err_of(b10), err_of(b11)});
        };

        // --- Stage D: Level 0 (1/1 res, 8x8-cell tiles -> 80x45 @ 640x360, 4x finer!) ---
        const auto& rl0 = ref_pyr_.lv[0];
        const auto& cl0 = cur_pyr_.lv[0];
        constexpr int ft = 8;
        const int fcols = (w + ft - 1) / ft;
        const int frows = (h + ft - 1) / ft;
        flow0_.assign(size_t(frows) * size_t(fcols), {});
        pool.parallel_for([&](int band, int bands) {
            for (int ty = band; ty < frows; ty += bands) {
                const int py = std::min(ty * ft, std::max(0, h - ft));
                const int p1y = std::clamp(ty / 2, 0, r1 - 1);
                for (int tx = 0; tx < fcols; ++tx) {
                    const int px = std::min(tx * ft, std::max(0, w - ft));
                    const int p1x = std::clamp(tx / 2, 0, c1 - 1);
                    float sdx[12], sdy[12];
                    int ns = 0;
                    auto add_s = [&](float vx, float vy) {
                        if (ns >= 12) return;
                        for (int k = 0; k < ns; ++k)
                            if (std::fabs(sdx[k] - vx) + std::fabs(sdy[k] - vy) <= 0.75f) return;
                        sdx[ns] = vx; sdy[ns] = vy; ++ns;
                    };
                    if (have_chain) {
                        const size_t ci = size_t(ty) * size_t(chain->cols) + size_t(tx);
                        if (chain->valid[ci]) add_s(chain->dx[ci], chain->dy[ci]);
                    }
                    const auto& par = flow1_[size_t(p1y) * size_t(c1) + size_t(p1x)];
                    add_s(par.vx * 2.0f, par.vy * 2.0f);
                    float ldx = 0.f, ldy = 0.f;
                    if (eval_lens_at(float(px + 4), float(py + 4), ldx, ldy))
                        add_s(ldx, ldy);
                    static constexpr int n4[4][2] = {{-1,0},{1,0},{0,-1},{0,1}};
                    for (const auto& o : n4) {
                        const int nx1 = p1x + o[0], ny1 = p1y + o[1];
                        if (nx1 >= 0 && nx1 < c1 && ny1 >= 0 && ny1 < r1) {
                            const auto& nb = flow1_[size_t(ny1) * size_t(c1) + size_t(nx1)];
                            add_s(nb.vx * 2.0f, nb.vy * 2.0f);
                        }
                    }
                    add_s(0.f, 0.f);

                    // Score each candidate with Census+ZMLuma cost PLUS geometric FB-consistency penalty!
                    // Kills false color-coincidence matches (e.g. skin vs tan wood plank) immediately.
                    float best_obj = 1e9f, best_c = 1e9f, best_x = sdx[0], best_y = sdy[0];
                    for (int k = 0; k < ns; ++k) {
                        const float c = patch8_cost(rl0, cl0, px, py, int(std::lround(sdx[k])), int(std::lround(sdy[k])));
                        if (c >= 1e8f) continue;
                        const float fbe = fb_error_l0(float(px + 4), float(py + 4), sdx[k], sdy[k]);
                        const float fb_tol = std::max(4.0f, 0.14f * (std::fabs(sdx[k]) + std::fabs(sdy[k])));
                        const float fb_pen = (fbe > fb_tol) ? std::min(0.14f, 0.015f * (fbe - fb_tol)) : 0.f;
                        if (c + fb_pen < best_obj) {
                            best_obj = c + fb_pen;
                            best_c = c;
                            best_x = sdx[k];
                            best_y = sdy[k];
                        }
                    }
                    const int init_ix = int(std::lround(best_x)), init_iy = int(std::lround(best_y));
                    if (best_c < 1e8f) {
                        const int nit = (best_c < 0.09f) ? 1 : 2;
                        dis_refine_patch8(cl0, rl0, px, py, best_x, best_y, nit, 2.0f);
                    }
                    const int fin_ix = int(std::lround(best_x)), fin_iy = int(std::lround(best_y));
                    const float fc = (fin_ix == init_ix && fin_iy == init_iy)
                        ? best_c
                        : patch8_cost(rl0, cl0, px, py, fin_ix, fin_iy);
                    const float fbe = fb_error_l0(float(px + 4), float(py + 4), best_x, best_y);
                    const float fb_tol = std::max(4.5f, 0.15f * (std::fabs(best_x) + std::fabs(best_y)));
                    // Reserve hard 8x8 tile occlusion strictly for unmistakable geometric disocclusions
                    // so foliage/TAA noise never pops tiles on/off from frame to frame.
                    const bool occ = (fbe > fb_tol * 2.2f) || (fbe > fb_tol * 1.40f && fc > 0.24f);
                    const uint8_t st = (!occ && fc < 0.22f) ? 1 : (fc < 1e8f ? 2 : 0);
                    flow0_[size_t(ty) * size_t(fcols) + size_t(tx)] = {best_x, best_y, fc, st, uint8_t(occ ? 1 : 0)};
                }
            }
        });

        // 3x3 outlier cleanup on 8x8 fine flow grid (snaps isolated speckles to supported neighbors).
        std::vector<FlowCell> clean0 = flow0_;
        for (int ty = 0; ty < frows; ++ty) {
            const int py = std::min(ty * ft, std::max(0, h - ft));
            for (int tx = 0; tx < fcols; ++tx) {
                const int px = std::min(tx * ft, std::max(0, w - ft));
                const size_t tidx = size_t(ty) * size_t(fcols) + size_t(tx);
                const auto& fv = flow0_[tidx];
                int same_nb = 0;
                for (int oy = -1; oy <= 1; ++oy) {
                    const int ny = ty + oy;
                    if (ny < 0 || ny >= frows) continue;
                    for (int ox = -1; ox <= 1; ++ox) {
                        if (!ox && !oy) continue;
                        const int nx = tx + ox;
                        if (nx < 0 || nx >= fcols) continue;
                        const auto& nb = flow0_[size_t(ny) * size_t(fcols) + size_t(nx)];
                        if (nb.state == 1 && (std::fabs(nb.vx - fv.vx) + std::fabs(nb.vy - fv.vy) <= 5.0f))
                            ++same_nb;
                    }
                }
                if (fv.state == 1 && !fv.occluded && same_nb >= 2) continue;
                float best_c = (fv.state == 0) ? 1e9f : fv.cost * (same_nb == 0 ? 1.30f : 1.10f);
                FlowCell best_fv = fv;
                for (int oy = -1; oy <= 1; ++oy) {
                    const int ny = ty + oy;
                    if (ny < 0 || ny >= frows) continue;
                    for (int ox = -1; ox <= 1; ++ox) {
                        if (!ox && !oy) continue;
                        const int nx = tx + ox;
                        if (nx < 0 || nx >= fcols) continue;
                        const auto& nb = flow0_[size_t(ny) * size_t(fcols) + size_t(nx)];
                        if (nb.state != 1 || nb.occluded) continue;
                        const float c = patch8_cost(rl0, cl0, px, py, int(std::lround(nb.vx)), int(std::lround(nb.vy)));
                        const float fbe = fb_error_l0(float(px + 4), float(py + 4), nb.vx, nb.vy);
                        const float fb_tol = std::max(4.5f, 0.15f * (std::fabs(nb.vx) + std::fabs(nb.vy)));
                        if (c < best_c && (fbe <= fb_tol || (fbe <= fb_tol * 2.0f && c < 0.12f))) {
                            best_c = c;
                            best_fv = {nb.vx, nb.vy, c, uint8_t(c < 0.22f ? 1 : 2), 0};
                        }
                    }
                }
                clean0[tidx] = best_fv;
            }
        }
        flow0_.swap(clean0);
        last_hidden_tiles_ = last_weak_tiles_ = 0;
        last_total_tiles_ = uint64_t(flow0_.size());
        for (const auto& fv : flow0_) {
            if (fv.occluded) ++last_hidden_tiles_;
            else if (fv.state != 1) ++last_weak_tiles_;
        }

        // --- Stage E: Smooth Same-Layer Bilinear Warp + 5-Tap Census+RGB Silhouette Selector ---
        const uint8_t* c_cen = cl0.census.data();
        const uint8_t* r_cen = rl0.census.data();
        pool.parallel_for([&](int band, int bands) {
            for (int ty = band; ty < frows; ty += bands) {
                const int y = ty * ft;
                const int th = std::min(ft, h - y);
                strips_[size_t(y / tile)].matches = fcols;
                if ((y + th - 1) / tile != y / tile) strips_[size_t((y + th - 1) / tile)].matches = fcols;
                for (int tx = 0; tx < fcols; ++tx) {
                    const int x = tx * ft;
                    const int tw = std::min(ft, w - x);
                    const size_t tidx = size_t(ty) * size_t(fcols) + size_t(tx);
                    const FlowCell& fv = flow0_[tidx];
                    const float vx = fv.vx, vy = fv.vy;

                    // Detect depth boundary (>= 6 cells jump) vs smooth same-layer neighborhood.
                    float ax = vx, ay = vy;
                    bool has_alt = false;
                    float best_nb_diff = 0.f;
                    for (int oy = -1; oy <= 1; ++oy) {
                        const int ny = ty + oy;
                        if (ny < 0 || ny >= frows) continue;
                        for (int ox = -1; ox <= 1; ++ox) {
                            if (!ox && !oy) continue;
                            const int nx = tx + ox;
                            if (nx < 0 || nx >= fcols) continue;
                            const auto& nb = flow0_[size_t(ny) * size_t(fcols) + size_t(nx)];
                            if (nb.state != 1 || nb.occluded) continue;
                            const float d = std::fabs(nb.vx - vx) + std::fabs(nb.vy - vy);
                            if (d >= 6.0f && d > best_nb_diff) {
                                // Only offer a competing silhouette layer if it is geometrically FB-consistent here
                                // (prevents un-occluding a true disocclusion with a neighbor's occluded shift!).
                                const float alt_fbe = fb_error_l0(float(x + 4), float(y + 4), nb.vx, nb.vy);
                                const float alt_tol = std::max(5.5f, 0.18f * (std::fabs(nb.vx) + std::fabs(nb.vy)));
                                if (alt_fbe <= alt_tol) {
                                    best_nb_diff = d;
                                    ax = nb.vx; ay = nb.vy;
                                    has_alt = true;
                                }
                            }
                        }
                    }

                    // For smooth interior tiles (zoom, roll, curved surfaces), pre-fetch 4 cardinal same-layer
                    // neighbors so flow interpolates continuously with zero 8x8 tile steps!
                    const bool smooth_interp = !has_alt && !fv.occluded;
                    float vx_l = vx, vy_l = vy, vx_r = vx, vy_r = vy;
                    float vx_u = vx, vy_u = vy, vx_d = vx, vy_d = vy;
                    if (smooth_interp) {
                        auto same_nb_v = [&](int nx, int ny, float& ox, float& oy) {
                            if (nx < 0 || nx >= fcols || ny < 0 || ny >= frows) return;
                            const auto& nb = flow0_[size_t(ny) * size_t(fcols) + size_t(nx)];
                            if (nb.state == 1 && !nb.occluded &&
                                (std::fabs(nb.vx - vx) + std::fabs(nb.vy - vy) < 5.0f)) {
                                ox = nb.vx; oy = nb.vy;
                            }
                        };
                        same_nb_v(tx - 1, ty, vx_l, vy_l);
                        same_nb_v(tx + 1, ty, vx_r, vy_r);
                        same_nb_v(tx, ty - 1, vx_u, vy_u);
                        same_nb_v(tx, ty + 1, vx_d, vy_d);
                    }

                    const float* ref_p = ref.data();
                    const float* del_p = delta.data();
                    auto sample_bilin = [&](const float* src_img, float sx, float sy, float out_rgb[3]) {
                        const float cx = std::clamp(sx, 0.f, float(w - 1));
                        const float cy = std::clamp(sy, 0.f, float(h - 1));
                        const int ix0 = int(cx), iy0 = int(cy);
                        const int ix1 = std::min(w - 1, ix0 + 1), iy1 = std::min(h - 1, iy0 + 1);
                        const float fx = cx - float(ix0), fy = cy - float(iy0);
                        const float w00 = (1.f - fx) * (1.f - fy), w01 = fx * (1.f - fy);
                        const float w10 = (1.f - fx) * fy, w11 = fx * fy;
                        const float* r0 = src_img + size_t(iy0) * stride;
                        const float* r1 = src_img + size_t(iy1) * stride;
                        const int i0 = ix0 * 3, i1 = ix1 * 3;
                        out_rgb[0] = r0[i0 + 0]*w00 + r0[i1 + 0]*w01 + r1[i0 + 0]*w10 + r1[i1 + 0]*w11;
                        out_rgb[1] = r0[i0 + 1]*w00 + r0[i1 + 1]*w01 + r1[i0 + 1]*w10 + r1[i1 + 1]*w11;
                        out_rgb[2] = r0[i0 + 2]*w00 + r0[i1 + 2]*w01 + r1[i0 + 2]*w10 + r1[i1 + 2]*w11;
                    };
                    auto sample_bilin_pair = [&](float sx, float sy, float p_out[3], float e_out[3]) {
                        const float cx = std::clamp(sx, 0.f, float(w - 1));
                        const float cy = std::clamp(sy, 0.f, float(h - 1));
                        const int ix0 = int(cx), iy0 = int(cy);
                        const int ix1 = std::min(w - 1, ix0 + 1), iy1 = std::min(h - 1, iy0 + 1);
                        const float fx = cx - float(ix0), fy = cy - float(iy0);
                        const float w00 = (1.f - fx) * (1.f - fy), w01 = fx * (1.f - fy);
                        const float w10 = (1.f - fx) * fy, w11 = fx * fy;
                        const size_t y0o = size_t(iy0) * stride, y1o = size_t(iy1) * stride;
                        const int i0 = ix0 * 3, i1 = ix1 * 3;
                        const float* pr0 = ref_p + y0o, *pr1 = ref_p + y1o;
                        const float* er0 = del_p + y0o, *er1 = del_p + y1o;
                        p_out[0] = pr0[i0 + 0]*w00 + pr0[i1 + 0]*w01 + pr1[i0 + 0]*w10 + pr1[i1 + 0]*w11;
                        p_out[1] = pr0[i0 + 1]*w00 + pr0[i1 + 1]*w01 + pr1[i0 + 1]*w10 + pr1[i1 + 1]*w11;
                        p_out[2] = pr0[i0 + 2]*w00 + pr0[i1 + 2]*w01 + pr1[i0 + 2]*w10 + pr1[i1 + 2]*w11;
                        e_out[0] = er0[i0 + 0]*w00 + er0[i1 + 0]*w01 + er1[i0 + 0]*w10 + er1[i1 + 0]*w11;
                        e_out[1] = er0[i0 + 1]*w00 + er0[i1 + 1]*w01 + er1[i0 + 1]*w10 + er1[i1 + 1]*w11;
                        e_out[2] = er0[i0 + 2]*w00 + er0[i1 + 2]*w01 + er1[i0 + 2]*w10 + er1[i1 + 2]*w11;
                    };
                    auto sample_oob = [&](float sx, float sy) -> bool {
                        return sx < -1.5f || sy < -1.5f || sx > float(w) + 0.5f || sy > float(h) + 0.5f;
                    };
                    // 5-tap cross combining Census structure + RGB L1 (immune to single-blade grass spoofing & exposure shifts!)
                    auto cross5_struct_err = [&](int px, int py, float mvx, float mvy, float center_rgb) -> float {
                        static constexpr int kTap[4][2] = {{-2, 0}, {2, 0}, {0, -2}, {0, 2}};
                        const int ivx = int(std::lround(mvx)), ivy = int(std::lround(mvy));
                        float total = 1.6f * center_rgb;
                        const int crx = px - ivx, cry = py - ivy;
                        if (crx >= 0 && cry >= 0 && crx < w && cry < h) {
                            total += 0.25f * float(__builtin_popcount(unsigned(c_cen[size_t(py) * w + px] ^ r_cen[size_t(cry) * w + crx]))) * 0.125f;
                        }
                        for (int t = 0; t < 4; ++t) {
                            const int qx = std::clamp(px + kTap[t][0], 0, w - 1);
                            const int qy = std::clamp(py + kTap[t][1], 0, h - 1);
                            const int rx = qx - ivx, ry = qy - ivy;
                            if (rx < 0 || ry < 0 || rx >= w || ry >= h) {
                                total += 0.40f;
                            } else {
                                const float* cp = cur.data() + size_t(qy) * stride + size_t(qx) * 3;
                                const float* rp = ref.data() + size_t(ry) * stride + size_t(rx) * 3;
                                const float rgb_d = std::fabs(cp[0] - rp[0]) + std::fabs(cp[1] - rp[1]) + std::fabs(cp[2] - rp[2]);
                                const float cen_d = float(__builtin_popcount(unsigned(c_cen[size_t(qy) * w + qx] ^ r_cen[size_t(ry) * w + rx]))) * 0.125f;
                                total += 0.70f * rgb_d + 0.35f * cen_d;
                            }
                        }
                        return total;
                    };

                    for (int j = 0; j < th; ++j) {
                        const int py = y + j;
                        const float* crow = cur.data() + size_t(py) * stride;
                        float* prow = proxy_.data() + size_t(py) * stride;
                        float* erow = edit_.data() + size_t(py) * stride;
                        const float wy = (float(j) - 3.5f) * 0.125f; // [-0.4375, +0.4375]
                        const float vxy_base = (wy < 0.f) ? (vx + (vx_u - vx) * (-wy)) : (vx + (vx_d - vx) * wy);
                        const float vyy_base = (wy < 0.f) ? (vy + (vy_u - vy) * (-wy)) : (vy + (vy_d - vy) * wy);
                        for (int i = 0; i < tw; ++i) {
                            const int px = x + i;
                            const int po = px * 3;
                            float mvx = vx, mvy = vy;
                            if (smooth_interp) {
                                const float wx = (float(i) - 3.5f) * 0.125f;
                                mvx = vxy_base + ((wx < 0.f) ? ((vx_l - vx) * (-wx)) : ((vx_r - vx) * wx));
                                mvy = vyy_base + ((wx < 0.f) ? ((vy_l - vy) * (-wx)) : ((vy_r - vy) * wx));
                            }
                            const float sx1 = float(px) - mvx, sy1 = float(py) - mvy;
                            float p1[3], e1[3];
                            sample_bilin_pair(sx1, sy1, p1, e1);
                            float err1 = (sample_oob(sx1, sy1) || fv.occluded) ? 1e6f :
                                (std::fabs(crow[po + 0] - p1[0]) + std::fabs(crow[po + 1] - p1[1]) + std::fabs(crow[po + 2] - p1[2]));
                            if (has_alt && (fv.state != 1 || fv.occluded || err1 > 0.11f)) {
                                const float sx2 = float(px) - ax, sy2 = float(py) - ay;
                                if (!sample_oob(sx2, sy2)) {
                                    float p2[3];
                                    sample_bilin(ref.data(), sx2, sy2, p2);
                                    const float err2 = std::fabs(crow[po + 0] - p2[0]) +
                                                       std::fabs(crow[po + 1] - p2[1]) +
                                                       std::fabs(crow[po + 2] - p2[2]);
                                    if (err2 < (fv.occluded ? 0.18f : 0.28f) && (fv.state != 1 || fv.occluded || err2 < err1)) {
                                        const float c1 = (err1 > 1e5f) ? 1.15f : cross5_struct_err(px, py, mvx, mvy, err1);
                                        const float c2 = cross5_struct_err(px, py, ax, ay, err2);
                                        const float ratio = c2 / std::max(c1, 1e-4f);
                                        if (ratio < 0.82f) {
                                            float e2[3];
                                            sample_bilin(del_p, sx2, sy2, e2);
                                            const float t = (err1 > 1e5f)
                                                ? 1.0f
                                                : std::clamp((0.82f - ratio) * (1.0f / 0.24f), 0.0f, 1.0f);
                                            const float a = t * t * (3.0f - 2.0f * t);
                                            const float oma = 1.0f - a;
                                            p1[0] = p1[0] * oma + p2[0] * a;
                                            p1[1] = p1[1] * oma + p2[1] * a;
                                            p1[2] = p1[2] * oma + p2[2] * a;
                                            e1[0] = e1[0] * oma + e2[0] * a;
                                            e1[1] = e1[1] * oma + e2[1] * a;
                                            e1[2] = e1[2] * oma + e2[2] * a;
                                            err1 = (err1 > 1e5f) ? err2 : (err1 * oma + err2 * a);
                                        }
                                    }
                                }
                            }
                            if (err1 > 1e5f) {
                                // Geometrically FB-occluded or out-of-frame pixel: force clean mismatch
                                // so color-guided disocclusion fill replaces it without stamping a ghost!
                                prow[po + 0] = (crow[po + 0] > 0.5f) ? 0.0f : 1.0f;
                                prow[po + 1] = (crow[po + 1] > 0.5f) ? 0.0f : 1.0f;
                                prow[po + 2] = (crow[po + 2] > 0.5f) ? 0.0f : 1.0f;
                                erow[po + 0] = 0.0f; erow[po + 1] = 0.0f; erow[po + 2] = 0.0f;
                            } else {
                                prow[po + 0] = p1[0]; prow[po + 1] = p1[1]; prow[po + 2] = p1[2];
                                erow[po + 0] = e1[0]; erow[po + 1] = e1[1]; erow[po + 2] = e1[2];
                            }
                        }
                    }
                }
            }
        });
        blocks_ = frows * fcols;
        return true;
    }

    // Caller guarantees a nine-pixel halo around the 16x16 reference tile.
    // Returns a current-to-previous residual in proxy pixels.
    static bool match_residual(const float* ref,const float* cur,int stride,
                               int gx,int gy,float& rx,float& ry) {
        return match(ref,cur,stride,gx,gy,rx,ry);
    }
    int blocks() const { return blocks_; }
    int traced() const { return traced_; }
    uint64_t last_hidden_tiles() const { return last_hidden_tiles_; }
    uint64_t last_weak_tiles() const { return last_weak_tiles_; }
    uint64_t last_total_tiles() const { return last_total_tiles_; }
    const LensModel& last_lens() const { return lens_; }

    // Evaluate share of valid chained moves that pass build_multilayer's own L0 structural/colour
    // check (patch8_cost < 0.22f) for --flow-steps=record telemetry without modifying screen output.
    void audit_chain_color_check(const std::vector<float>& ref, ProxyView cur,
                                 int w, int h, returnal_fast::ThreadPool& pool, uint64_t ref_seq,
                                 const hexen::flow_steps::ChainField& chain,
                                 uint64_t& out_proposals, uint64_t& out_passed) {
        out_proposals = out_passed = 0;
        if (chain.empty() || chain.width != w || chain.height != h) return;
        if (ref.size() != size_t(w) * size_t(h) * 3u || cur.size() != ref.size()) return;
        build_pyramid(ref.data(), w, h, ref_pyr_, pool, ref_seq);
        build_pyramid(cur.data(), w, h, cur_pyr_, pool, 0);
        const auto& rl0 = ref_pyr_.lv[0];
        const auto& cl0 = cur_pyr_.lv[0];
        for (int ty = 0; ty < chain.rows; ++ty) {
            const int py = std::min(ty * 8, std::max(0, h - 8));
            for (int tx = 0; tx < chain.cols; ++tx) {
                const size_t i = size_t(ty) * size_t(chain.cols) + size_t(tx);
                if (!chain.valid[i]) continue;
                const int px = std::min(tx * 8, std::max(0, w - 8));
                ++out_proposals;
                const float c = patch8_cost(rl0, cl0, px, py,
                                            int(std::lround(chain.dx[i])), int(std::lround(chain.dy[i])));
                if (c < 0.22f) ++out_passed;
            }
        }
    }
    void clear_temporal_coarse() {
        prev_coarse_.clear();
        prev_nx_ = prev_ny_ = prev_w_ = prev_h_ = 0;
        prev_key_ms_ = prev_target_ms_ = 0.0;
        lens_ = {};
        ref_pyr_.seq = 0;
        ref_pyr_.w = ref_pyr_.h = 0;
    }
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
