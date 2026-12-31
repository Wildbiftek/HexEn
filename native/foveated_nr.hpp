#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace foveated {

// The pair policy is a separate opt-in. Existing 1x profiles stay uniform on 2x.
enum class Single : uint8_t { Step, Grid384, Grid320, Super640 };
inline constexpr const char* single_names[] = {"step","384","320","800"};
inline const char* name(Single s) { return single_names[static_cast<unsigned>(s)]; }
enum class Pair : uint8_t { Off, First, Balanced, Dense, Both, Mixed, Fast };
inline constexpr const char* policies[] = {"off","first","balanced","dense","both","mixed","fast"};
inline const char* name(Pair p) { return policies[static_cast<unsigned>(p)]; }

// Async motion and scene rejection both require a uniform output grid.
constexpr bool first_only(Pair p) {
    return p==Pair::First || p==Pair::Balanced || p==Pair::Dense;
}

// One atomic snapshot per frame. The two inspection flags are session-only.
struct Settings {
    bool enabled = false;
    uint8_t width = 60, height = 60;
    int8_t x = 0, y = 0;
    uint8_t preview:4, outline:4; // preview 0=output, 1/2=input. Outline uses pass bits.
    Single single;
    Pair pair;

    constexpr Settings(bool on=false,uint8_t w=60,uint8_t h=60,int8_t dx=0,int8_t dy=0,
                       uint8_t view=0,uint8_t lines=0,Pair p=Pair::Off,Single grid=Single::Step)
        : enabled(on),width(w),height(h),x(dx),y(dy),preview(view),outline(lines),single(grid),pair(p) {}

    static int limit(int size) { return (100 - size) / 2 - 2; }
    void normalize() {
        width = std::clamp<int>(width, 20, 75);
        height = std::clamp<int>(height, 20, 75);
        x = std::clamp<int>(x, -limit(width), limit(width));
        y = std::clamp<int>(y, -limit(height), limit(height));
    }
    bool same_geometry(const Settings& b) const {
        return enabled == b.enabled && (!enabled ||
            (width == b.width && height == b.height && x == b.x && y == b.y && pair == b.pair && single == b.single));
    }
    bool operator==(const Settings& b) const {
        return same_geometry(b) && preview == b.preview && outline == b.outline;
    }
};
static_assert(sizeof(Settings)==8);

// Fixed-center peripheral compression, inspired by Yuri Grib's Optimizer FPS
// for DLSS5 and Wilsjo2's OptiScaler integration. All coordinates are texel edges.
// Each shoulder maps distance d to d/(1+k*d), with unit slope at the join.
// The inverse just reverses the sign of k. Only table construction uses doubles.
struct Axis {
    int reference = 0, work = 0;
    double left = 0, right = 0, translation = 0, kl = 0, kr = 0;

    bool build(int ref, int available, int percent, int offset) {
        reference = ref;
        work = std::min(available, ref);
        const double center = ref * (0.5 + offset * 0.01);
        left = center - ref * percent * 0.005;
        right = center + ref * percent * 0.005;
        const double outside = left + ref - right;
        if (left < 1 || ref-right < 1 || work-(right-left) < 2) return false;
        // Split the removed samples in proportion to the two margins. Keeping
        // the translation integral preserves the large grid's central phase.
        translation = -std::round((ref-work) * left / outside);
        const double a = left+translation, b = work-right-translation;
        if (a < 1 || b < 1) return false;
        kl = 1/a - 1/left;
        kr = 1/b - 1/(ref-right);
        return true;
    }
    double transform(double x, bool inverse) const {
        if (inverse) x -= translation;
        const double edge = std::clamp(x, left, right), d = x-edge;
        const double k = d < 0 ? kl : kr;
        return edge + d/(1 + (inverse ? -k : k)*std::abs(d)) + (inverse ? 0 : translation);
    }
    void tables(int n, int off, int grid, std::vector<int>& a, std::vector<int>& b,
                std::vector<int>& lo, std::vector<int>& hi, std::vector<float>& frac) const {
        auto sample = [&](double t) {
            return std::clamp(int(transform(t,true)*n/reference),0,n-1);
        };
        for (int i=0; i<work; ++i) {
            a[i]=sample(i+.25);
            b[i]=sample(i+.75);
        }
        for (int i=0; i<n; ++i) {
            const float g=std::clamp(float(off+transform((i+.5)*reference/n,false)-.5),0.f,float(grid-1));
            lo[i]=int(g);
            hi[i]=std::min(grid-1,lo[i]+1);
            frac[i]=g-lo[i];
        }
    }
};

// Reserve at least 3/8 of the original samples outside the protected span.
// With a 512 -> 320 reduction this limits the protected axis to 40%.
// Compute each axis after aspect fitting, so unused padding costs no detail.
inline int protected_span(int requested,int ref,int work) {
    return std::min(requested, (8*work-3*ref)*100/(5*ref));
}

struct Layout {
    Axis x,y;
    bool build(int w,int h,int rw,int rh,int gw,int gh,Settings s,bool dense=false,bool fixed_grid=false) {
        if (w<16 || h<16 || gw<16 || gh<16 || gw>=rw || gh>=rh ||
            (fixed_grid ? (gw*8<rw*5 || gh*8<rh*5) :
             dense ? (gw*4<rw*3 || gh*4<rh*3 || s.width>65 || s.height>65) :
                     (gw*5<rw*4 || gh*5<rh*4))) return false;
        s.normalize();
        const int fw=std::min(rw,int(std::lround(double(w)*rh/h)));
        const int fh=std::min(rh,int(std::lround(double(h)*rw/w)));
        if (fixed_grid) {
            s.width=protected_span(s.width,fw,gw);
            s.height=protected_span(s.height,fh,gh);
        }
        return x.build(fw,gw,s.width,s.x) && y.build(fh,gh,s.height,s.y);
    }
};

// Destination texel -> scene fraction -> source texel. Only used to build
// the cached NEON bridge tables. Clamp padding to the nearest active sample.
inline float bridge(int c,int off2,int fit2,const Axis* second,int off1,const Axis& first) {
    double t=std::clamp(c-off2,0,fit2-1)+.5;
    double scene=second ? second->transform(t,true)/second->reference : t/fit2;
    return float(off1+std::clamp(first.transform(scene*first.reference,false)-.5,0.,double(first.work-1)));
}

struct Grid { int w=0,h=0; };
struct Leg {
    int graph=-1, density=-1;
    Layout map;
    bool warped() const { return density>=0; }
};
struct Plan {
    Leg first,second;
    bool active() const { return first.warped(); }
    // True only when the final output/display grid (second pass if 2x, else first) is warped.
    // In 2x Async foveation (First / Balanced / Dense), grid1 is foveated for Pass 1 on HTP
    // while grid2 (and thus flow, short-steps, and reconstruction) stays 100% uniform.
    bool output_warped() const { return second.graph>=0 ? second.warped() : first.warped(); }
    bool shared() const { return first.graph>=0 && first.graph==second.graph; }
};

template<class Presets,class Size>
int smaller(const Presets& presets,Size size,int graph) {
    const Grid ref=size(graph);
    int best=-1,area=0;
    for (int i=0;i<int(presets.size());++i) {
        const auto& p=presets[i];
        if (p.is_2x || p.is_tile_ref) continue;
        const Grid g=size(p.pass1_idx);
        if (g.w<ref.w && g.h<ref.h && g.w*g.h>area) {
            best=i;
            area=g.w*g.h;
        }
    }
    return best;
}

// Step reduces the working grid by one rung. Balanced targets the next
// rung's density on a grid two steps down. Dense is the only policy that
// can directly compress 512 into 384 (including on shorter ladders).
template<class Presets,class Size>
Plan plan_pair(const Presets& presets,Size size,int selected,int w,int h,Settings s,bool sync=true) {
    if (!sync && !first_only(s.pair)) return {};
    if (!s.enabled || s.pair==Pair::Off || selected<0 || selected>=int(presets.size())) return {};
    const auto& p=presets[selected];
    if (!p.is_2x || p.is_tile_ref || p.pass2_idx<0) return {};
    auto leg=[&](int graph,bool two_steps,bool dense,Leg& out) {
        int step=smaller(presets,size,graph);
        if (step<0) return false;
        int mid=presets[step].pass1_idx;
        if (two_steps) {
            const auto from=size(graph),to=size(mid);
            if (to.w*5<from.w*4 || to.h*5<from.h*4) {
                if (!dense) return false;
            } else {
                step=smaller(presets,size,mid);
                if (step<0) return false;
            }
        }
        out.graph=presets[step].pass1_idx;
        out.density=two_steps && !dense ? mid : graph;
        const Grid ref=size(out.density),work=size(out.graph);
        return out.map.build(w,h,ref.w,ref.h,work.w,work.h,s,dense);
    };
    Plan plan;
    const bool deep=s.pair==Pair::Balanced || s.pair==Pair::Dense ||
                    s.pair==Pair::Mixed || s.pair==Pair::Fast;
    if (!leg(p.pass1_idx,deep,s.pair==Pair::Dense,plan.first)) return {};
    if (!first_only(s.pair)) {
        if (!leg(p.pass2_idx,s.pair==Pair::Fast,false,plan.second)) return {};
    } else plan.second.graph=p.pass2_idx;
    // One engine owns one map. The same-grid fast path requires identical sampling.
    if (plan.shared() && plan.first.density!=plan.second.density) return {};
    const auto a=size(plan.first.graph),b=size(plan.second.graph);
    if (a.w>b.w || a.h>b.h) return {};
    return plan;
}

template<class Presets, class Engines>
int resolve(const Presets& presets,const Engines& engines,int selected,bool sync,int passes,
            int w,int h,Settings s,Layout& layout,bool allow_async_1x=false) {
    if (!s.enabled || (!sync && !allow_async_1x) || passes!=1 || selected<0 || selected>=int(presets.size())) return -1;
    const auto& ref=presets[selected];
    if (ref.is_tile_ref || ref.is_2x) return -1;
    auto size=[&](int i){return Grid{engines[i]->grid_w(),engines[i]->grid_h()};};
    const Grid large=size(ref.pass1_idx);
    if (s.single == Single::Super640) {
        // Super-foveated native 640x360 filter: targets an effective 800x450 center
        // (exact 5:4 = 1.25x center magnification, +56% center pixel density; on 16:10
        // 2880x1800 reclaims all 640x360 columns for a 720x450 effective center).
        if (large.w != 640 || large.h != 360) return -1;
        return layout.build(w, h, 800, 450, large.w, large.h, s, false, false) ? selected : -1;
    }
    const bool fixed=s.single!=Single::Step;
    int best=-1;
    if (fixed) {
        // Never approximate an explicit request with a different working grid.
        if (large.w!=448 && large.w!=512) return -1;
        const int target=s.single==Single::Grid384 ? 384 : 320;
        for (int i=0;i<int(presets.size());++i) {
            const auto& p=presets[i];
            if (!p.is_2x && !p.is_tile_ref && size(p.pass1_idx).w==target) {
                best=i;
                break;
            }
        }
    } else best=smaller(presets,size,ref.pass1_idx);
    if (best<0) return -1;
    Grid small=size(presets[best].pass1_idx);
    return layout.build(w,h,large.w,large.h,small.w,small.h,s,false,fixed) ? best : -1;
}

// GPU constant-buffer representation of up to two foveated legs (Pass-1 grid1 and Output grid2).
// Mirrors Axis::transform() in float32 for DX12 (b4) and Vulkan (FoveaUBO).
struct GpuAxis {
    float left = 0.0f, right = 0.0f, translation = 0.0f, reference = 0.0f;
    float kl = 0.0f, kr = 0.0f, work = 0.0f, off = 0.0f;
    bool active() const { return work > 0.0f && reference > 0.0f; }
};
struct GpuWarp {
    GpuAxis g1_x{}, g1_y{};
    GpuAxis g2_x{}, g2_y{};
    bool any() const { return g1_x.active() || g2_x.active(); }
    bool operator==(const GpuWarp& o) const {
        return std::memcmp(this, &o, sizeof(*this)) == 0;
    }
};
static_assert(sizeof(GpuAxis) == 32);
static_assert(sizeof(GpuWarp) == 128);

inline float gpu_eval_axis(const GpuAxis& a, float x, bool inverse) {
    if (inverse) x -= a.translation;
    const float edge = std::clamp(x, a.left, a.right);
    const float d = x - edge;
    const float k = (d < 0.0f) ? a.kl : a.kr;
    return edge + d / (1.0f + (inverse ? -k : k) * std::fabs(d)) + (inverse ? 0.0f : a.translation);
}

inline GpuAxis pack_gpu_axis(const Axis& a, int grid_dim) {
    GpuAxis out{};
    if (a.work <= 0 || a.reference <= 0) return out;
    out.left = float(a.left);
    out.right = float(a.right);
    out.translation = float(a.translation);
    out.reference = float(a.reference);
    out.kl = float(a.kl);
    out.kr = float(a.kr);
    out.work = float(a.work);
    out.off = float((grid_dim - a.work) / 2);
    return out;
}

inline GpuWarp make_gpu_warp(const Plan& plan, int g1_w, int g1_h, int g2_w, int g2_h, bool mixed_pair) {
    GpuWarp w{};
    if (!plan.active()) return w;
    if (!mixed_pair) {
        // 1x foveation or same-grid 2x foveation (grid1 unused; grid2 carries the sole working grid).
        const Leg& leg = (plan.second.graph >= 0 && plan.second.warped()) ? plan.second : plan.first;
        if (leg.warped()) {
            w.g2_x = pack_gpu_axis(leg.map.x, g2_w);
            w.g2_y = pack_gpu_axis(leg.map.y, g2_h);
        }
        return w;
    }
    if (plan.first.warped() && g1_w > 0 && g1_h > 0) {
        w.g1_x = pack_gpu_axis(plan.first.map.x, g1_w);
        w.g1_y = pack_gpu_axis(plan.first.map.y, g1_h);
    }
    if (plan.second.warped() && g2_w > 0 && g2_h > 0) {
        w.g2_x = pack_gpu_axis(plan.second.map.x, g2_w);
        w.g2_y = pack_gpu_axis(plan.second.map.y, g2_h);
    }
    return w;
}

} // namespace foveated
