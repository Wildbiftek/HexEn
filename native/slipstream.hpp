#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include "thermal_pacing.hpp"
#ifdef __aarch64__
#include <arm_neon.h>
#endif

namespace slipstream {
// The first 160x96 alpha samples of the existing area proxy carry 15 patches
// of native-resolution luminance. No RGB changes, extra readback or GPU fence.
using Patch = std::array<uint8_t,32*32>;
using Field = std::array<Patch,15>;
struct Vote {
    int x=0,y=0;
    bool valid=false;
    bool same(Vote b) const { return valid && b.valid && x==b.x && y==b.y; }
};
inline unsigned sad(const Patch& a,const Patch& b,int x,int y) {
    unsigned sum=0;
    for(int j=8;j<24;j+=2) {
        auto p=a.data()+32*j+8;
        auto q=b.data()+32*(j-y)+8-x;
#ifdef __aarch64__
        sum+=vaddlvq_u8(vabdq_u8(vld1q_u8(p),vld1q_u8(q)));
#else
        for(int i=0;i<16;++i) sum+=std::abs(int(p[i])-int(q[i]));
#endif
    }
    return sum;
}
inline Vote match(const Patch& a,const Patch& b) {
    const unsigned still=sad(a,b,0,0);
    if(still<128) return {};
    unsigned first=~0u,second=~0u;
    Vote v;
    auto search=[&](int radius,int exclude) {
        for(int y=-radius;y<=radius;++y)
            for(int x=-radius;x<=radius;++x) {
                if(std::max(std::abs(x),std::abs(y))<=exclude) continue;
                const auto d=sad(a,b,x,y);
                if(d<first) {
                    second=first;
                    first=d;
                    v={x,y,true};
                } else second=std::min(second,d);
            }
    };
    search(4,-1);
    // Verify the outer ring before accepting a repeating pattern. An
    // exact inner match can reject alternatives on their first differing row.
    if(first>32 || second<128) search(8,4);
    else {
        for(int y=-8;y<=8;++y) for(int x=-8;x<=8;++x) {
            if(std::max(std::abs(x),std::abs(y))<=4) continue;
            const auto* p=a.data()+32*8+8;
            const auto* q=b.data()+32*(8-y)+8-x;
#ifdef __aarch64__
            if(vaddlvq_u8(vabdq_u8(vld1q_u8(p),vld1q_u8(q)))>64) continue;
#else
            unsigned d=0;
            for(int k=0;k<16;++k) d+=std::abs(int(p[k])-int(q[k]));
            if(d>64) continue;
#endif
            second=std::min(second,sad(a,b,x,y));
        }
    }
    if(first>128*5 || first*2+64>=still || first*5+96>=second*4) return {};
    return v;
}

// Worker-local hysteresis. Use the shorter CPU wait only after multiple
// full jobs have fit with room to spare. Return immediately on a miss.
struct PollWindow {
    unsigned streak=0;
    bool saving=false;
    bool update(double period,double work,double queue,bool reserve) {
        const double slack=period-work-queue;
        if(reserve || !(period>=26 && period<=42 && work>0 && queue>=0 && slack>=5)) {
            streak=0;
            saving=false;
        } else if(!saving) {
            if(slack<8) streak=0;
            else if(++streak>=6) saving=true;
        }
        return saving;
    }
};

struct Prediction {
    int dx=0,dy=0;
    uint32_t mask=0;
    unsigned support=0;
    uint32_t packed() const {
        if(mask&0x8000u) return mask;
        return mask && (dx || dy) ? mask | (uint32_t(dx+8)<<16) | (uint32_t(dy+8)<<21) : 0;
    }
};
struct Predictor {
    Field frames[2]{};
    int index=0;
    Field& current() { return frames[index]; }
    std::array<Vote,15> prior{};
    double stamp=0,interval=0;
    void reset() { stamp=interval=0; prior={}; }
    Prediction advance(double ms) {
        const double dt=ms-stamp;
        const bool fresh=stamp>0 && dt>=12 && dt<=60;
        const bool stable=fresh && interval>0 && std::abs(dt-interval)<=.23*interval;
        std::array<Vote,15> votes{};
        if(fresh) for(unsigned i=0;i<15;++i) {
            const Vote v=match(frames[index][i],frames[1-index][i]);
            if(stable && v.same(prior[i])) votes[i]=v;
            prior[i]=v;
        }
        index=1-index;
        stamp=ms;
        interval=fresh?dt:0;
        Vote best;
        unsigned support=0;
        for(auto v:votes) {
            unsigned count=0;
            for(auto other:votes) count+=v.same(other);
            if(count>support) { best=v; support=count; }
        }
        if(support<10) return {0,0,0,support};
        // Suppress isolated votes and never cross a rejected tile in the shader.
        uint32_t mask=0;
        for(int i=0;i<15;++i) if(votes[i].same(best)) {
            int neighbors=(i%5 && best.same(votes[i-1])) + (i%5<4 && best.same(votes[i+1])) +
                          (i>=5 && best.same(votes[i-5])) + (i<10 && best.same(votes[i+5]));
            if(neighbors>=2) mask|=1u<<i;
        }
        return {int(std::round(best.x*.5)),int(std::round(best.y*.5)),mask,support};
    }
};

// Fit a subpixel minimum only when the center beats zero motion and
// alternatives outside its own basin. The wide patches use 8x8 box averages
// from the proxy pyramid so the search covers pans up to 64 source pixels.
struct Flow {
    float x=0,y=0;
    bool valid=false, wide=false;
    float speed() const { return std::max(std::abs(x),std::abs(y)); }
    bool agrees(Flow b,float ratio,float limit) const {
        return valid && b.valid && std::abs(x-ratio*b.x)<=limit && std::abs(y-ratio*b.y)<=limit;
    }
};
inline void camera_costs(const Patch& a,const Patch& b,uint16_t (&cost)[289]) {
#ifdef __aarch64__
    // Eight neighboring offsets share one current row. Pairwise sums stay
    // within 128 * 255 even for a black-to-white cut. Keep raster tie order.
    for(int y=0;y<17;++y) {
        for(int x=0;x<16;x+=8) {
            uint16x8_t sums[8]{};
            for(int row=0;row<8;++row) {
                const auto p=vld1q_u8(a.data()+32*(8+2*row)+8);
                const auto* q=b.data()+32*(16+2*row-y)+16-x;
                for(int j=0;j<8;++j)
                    sums[j]=vpadalq_u8(sums[j],vabdq_u8(p,vld1q_u8(q-j)));
            }
            for(int j=0;j<8;j+=4) {
                const auto ab=vpaddq_u16(sums[j],sums[j+1]);
                const auto cd=vpaddq_u16(sums[j+2],sums[j+3]);
                auto pairs=vpaddq_u16(ab,cd);
                vst1_u16(cost+17*y+x+j,vpadd_u16(vget_low_u16(pairs),vget_high_u16(pairs)));
            }
        }
        cost[17*y+16]=sad(a,b,8,y-8);
    }
#else
    for(int i=0;i<289;++i) cost[i]=sad(a,b,i%17-8,i/17-8);
#endif
}
using CameraCosts=uint16_t[17*17];
static_assert(128*255<=UINT16_MAX);
// One terminal outcome per comparable region. Count the last failed
// search scale only, so a retry can never inflate the rejection total.
struct MotionAudit {
    enum Bin { Stationary, Flat, Residual, Weak, Ambiguous, Tiny, Edge,
               NoPrior, Reversal, ScaleSwitch, Acceleration, Stable, Count };
    std::array<uint64_t,Count> regions{};
    enum Pair { Reset, Gap, Priming, Irregular, Comparable, Pairs };
    std::array<uint64_t,Pairs> intervals{};
    // Shadow-only paired scores, aggregated without retaining any motion.
    enum Clock { Tested, Timed, Equal, Both, RejectedToStable, StableToRejected,
                 Cluster, Verified, Skew, SkewGain, ClockCount };
    std::array<uint64_t,ClockCount> clock{};
    enum AccelBin { Triples, Measured, Uniform, Spatial, BackChecks, BackPassed, TimedWins, FixedWins, AccelCount };
    std::array<uint64_t,AccelCount> accel{};
    enum TrackBin { Dual, Regions, Mature, Clusters, Checks, Passed, Recovered, TrackCount };
    std::array<uint64_t,TrackCount> tracks{};
    enum LensBin { Eligible, Fit, Search, Matched, Reused, LensVerified, Won, LensCount };
    std::array<uint64_t,LensCount> lens{};
    // Observer-only peak support before neighborhood and reverse checks.
    std::array<uint64_t,16> rigid_peak{},scaled_peak{};
    std::array<uint64_t,4> scaled{};
};
inline Flow locate_known(const Patch& a,const Patch& b,int scale,CameraCosts& cost,
                         unsigned still,MotionAudit::Bin& reason) {
    if(still<128) { cost[144]=still; reason=MotionAudit::Flat; return {}; }
    camera_costs(a,b,cost);
    uint16_t minimum=UINT16_MAX;
    for(uint16_t d:cost) minimum=std::min(minimum,d);
    const unsigned first=minimum;
    if(first>128*9) { reason=MotionAudit::Residual; return {}; }
    if(first*4+64>=still*3) { reason=MotionAudit::Weak; return {}; }
    const int k=int(std::find(cost,cost+289,first)-cost);
    // Only candidates outside the winning 3x3 neighborhood compete.
    // Reject entire rows of clearly worse costs with one vector minimum.
    const unsigned limit=(first*5+96)/4;
    for(int row=0;row<17;++row) {
        const auto* q=cost+row*17;
#ifdef __aarch64__
        if(vminvq_u16(vminq_u16(vld1q_u16(q),vld1q_u16(q+8)))>limit && q[16]>limit) continue;
#endif
        for(int x=0;x<17;++x)
            if(q[x]<=limit && (std::abs(x-k%17)>1 || std::abs(row-k/17)>1)) {
                reason=MotionAudit::Ambiguous;
                return {};
            }
    }
    auto refine=[&](int pos,int stride) {
        if(!first || !pos || pos==16) return 0.f;
        float left=float(cost[k-stride]-first), right=float(cost[k+stride]-first);
        return .5f*(left-right)/std::max(1.f,left+right);
    };
    const bool wide=scale>1;
    Flow v{scale*(k%17-8+refine(k%17,1)),scale*(k/17-8+refine(k/17,17)),true,wide};
    if(v.speed()<(wide?.5f*scale:.7f)) { reason=MotionAudit::Tiny; return {}; }
    if(first>64 && (k%17==0 || k%17==16 || k/17==0 || k/17==16)) {
        reason=MotionAudit::Edge;
        return {};
    }
    return v;
}
inline Flow locate(const Patch& a,const Patch& b,int scale,CameraCosts& cost) {
    MotionAudit::Bin ignored;
    return locate_known(a,b,scale,cost,sad(a,b,0,0),ignored);
}

// Test the half-sample positions around the best integer displacement.
// A 4x/8x guide otherwise quantizes the *residual test* to 4/8 pixels,
// even though a successful vote is subsequently refined to subpixel phase.
inline unsigned phase_sad(const Patch& a,const Patch& b,int x2,int y2) {
    const int x=x2/2, y=y2/2, hx=x2%2, hy=(y2%2)*32;
    unsigned sum=0;
    for(int row=8;row<24;row+=2) {
        const auto* p=a.data()+32*row+8;
        const auto* q=b.data()+32*(row-y)+8-x;
#ifdef __aarch64__
        auto v=vld1q_u8(q);
        if(hx) v=vrhaddq_u8(v,vld1q_u8(q-hx));
        if(hy) {
            auto u=vld1q_u8(q-hy);
            if(hx) u=vrhaddq_u8(u,vld1q_u8(q-hy-hx));
            v=vrhaddq_u8(v,u);
        }
        sum+=vaddlvq_u8(vabdq_u8(vld1q_u8(p),v));
#else
        for(int i=0;i<16;++i) {
            auto sample=[&](int k) { return (q[k]+q[k-hx]+1)/2; };
            sum+=std::abs(p[i]-(sample(i)+sample(i-hy)+1)/2);
        }
#endif
    }
    return sum;
}

inline Flow phase_vote(const Patch& a,const Patch& b,int scale,const CameraCosts& cost,bool reverse=false) {
    // locate records the still cost even if it exits before the search.
    const auto still=cost[144];
    if(still<128) return {};
    // Compare competing basins at the same precision. An integer-only
    // runner-up can beat the true half-step position on fine textures.
    int peaks[3]{},u=0,v=0;
    unsigned best=~0u,other=~0u,integer=0;
    for(int n=0;n<3;++n) {
        int k=-1;
        for(int i=0;i<289;i++) {
            if(k>=0 && cost[i]>=cost[k]) continue;
            bool same=false;
            for(int j=0;j<n;++j)
                same|=std::abs(i%17-peaks[j]%17)<=1 && std::abs(i/17-peaks[j]/17)<=1;
            if(!same) k=i;
        }
        if(k<0 || cost[k]>128*18) break;
        peaks[n]=k;
        int x=(k%17-8)*2,y=(k/17-8)*2;
        unsigned d=cost[k];
        int px=x,py=y;
        for(int j=-1;j<=1;++j) for(int i=-1;i<=1;++i) {
            if((!i && !j) || std::abs(x+i)>16 || std::abs(y+j)>16) continue;
            unsigned trial=phase_sad(a,b,x+i,y+j);
            if(trial<d) { d=trial; px=x+i; py=y+j; }
        }
        if(d<best) {
            other=best; best=d; u=px; v=py; integer=cost[k];
        } else other=std::min(other,d);
    }
    if(best==~0u) return {};
    for(int i=0;i<289;++i) {
        if(std::abs(2*(i%17-8)-u)>2 || std::abs(2*(i/17-8)-v)>2)
            other=std::min(other,unsigned(cost[i]));
    }
    if(std::abs(u)>=16 || std::abs(v)>=16 ||
       best*8+64>=integer*7 || best>128*9 || best*4+64>=still*3 ||
       best*5+96>=other*4) return {};
    Flow out{.5f*scale*u,.5f*scale*v,true,scale>1};
    if(out.speed()<(scale>1?.5f*scale:.7f)) return {};
    if(!reverse) {
        CameraCosts opposite;
        camera_costs(b,a,opposite);
        const auto back=phase_vote(b,a,scale,opposite,true);
        if(!out.agrees(back,-1,0)) return {};
    }
    return out;
}

struct Camera {
    bool refine=false,depth=false,parallax=false;
    bool used_layers=false,used_reverse=false;
    unsigned inverse_checks=0,inverse_valid=0;
    std::array<Flow,15> refined_prior{};
    unsigned base_support=0,recovered=0,stationary=0;
    bool comparable=false;
    Field mid[2]{},coarse[2]{};
    std::array<Flow,15> prior{};
    std::array<uint32_t,16> shifts{};
    unsigned valid=0,wide=0,stable=0;
    static uint32_t encode(float dx,float dy) {
        return uint16_t(std::lround(dx*64)) | (uint32_t(uint16_t(std::lround(dy*64)))<<16);
    }
    bool uniform(uint32_t mask) const {
        if(mask!=0xffffu) return false;
        return std::all_of(shifts.begin()+1,shifts.begin()+15,[&](uint32_t v){ return v==shifts[0]; });
    }
    // Distinct layers beyond the shader's blend threshold produce exactly
    // zero interpolation. Require a margin around the floating point test.
    bool separate(uint32_t mask) const {
        for(int i=0;i<15;i++) if(mask&(1u<<i)) {
            const float x=int16_t(shifts[i])/64.f,y=int16_t(shifts[i]>>16)/64.f;
            for(int j=0;j<15;j++) if((mask&(1u<<j)) && shifts[i]!=shifts[j]) {
                const float dx=int16_t(shifts[j])/64.f-x,dy=int16_t(shifts[j]>>16)/64.f-y;
                if(dx*dx+dy*dy<=1.001f+.12f*(x*x+y*y)) return false;
            }
        }
        return true;
    }
    // No game depth buffer. Infer local layers from the direction and
    // speed of original-image motion on two successive intervals. A tip
    // may be supported by a bend, but never across a gap or by a chain
    // of successively different speeds. All three pairs must agree.
    static bool same_layer(Flow a,Flow b) {
        if(!a.valid || !b.valid || a.x*b.x+a.y*b.y<=0) return false;
        const float speed=std::min(a.speed(),b.speed());
        const float dx=a.x-b.x,dy=a.y-b.y;
        const float margin=(a.wide||b.wide?2.f:1.f)+.32f*speed;
        return dx*dx+dy*dy<=margin*margin;
    }
    // Parallax changes speed with distance. Use only the common heading
    // for this test, after checking each displacement in reverse.
    static bool heading(Flow a,Flow b) {
        const float dot=a.x*b.x+a.y*b.y,cross=a.x*b.y-a.y*b.x;
        return a.valid && b.valid && dot>0 && std::abs(cross)<=.25f*dot &&
               std::max(a.speed(),b.speed())<=4*std::min(a.speed(),b.speed());
    }
    static uint32_t layer_mask(const std::array<Flow,15>& votes,
                               const std::array<Flow,15>& previous,bool directions=false,
                               unsigned eligible=0x7fff,const std::array<Flow,15>* oldest=nullptr) {
        const auto agrees=directions ? heading : same_layer;
        uint32_t compatible[15]{},adjacent[15]{};
        for(int i=0;i<15;++i) if((eligible&(1u<<i)) && votes[i].valid) {
            for(int j=i+1;j<15;++j) {
                if(!(eligible&(1u<<j))) continue;
                const int distance=std::max(std::abs(i%5-j%5),j/5-i/5);
                if(distance>2 || !agrees(votes[i],votes[j]) ||
                   !agrees(previous[i],previous[j]) ||
                   (oldest && !agrees((*oldest)[i],(*oldest)[j]))) continue;
                compatible[i]|=1u<<j;
                compatible[j]|=1u<<i;
                if(distance==1) {
                    adjacent[i]|=1u<<j;
                    adjacent[j]|=1u<<i;
                }
            }
        }
        uint32_t mask=0;
        for(int i=0;i<15;++i) {
            const auto near_mask=adjacent[i];
            if(!(near_mask&(near_mask-1))) continue;
            for(int j=0;j<15;++j) if(near_mask&(1u<<j)) {
                auto third=near_mask&compatible[j];
                if(third) mask|=(1u<<i)|(1u<<j)|third;
            }
        }
        return mask;
    }
    static unsigned population(uint32_t mask) {
        unsigned count=0;
        for(;mask;mask&=mask-1) ++count;
        return count;
    }
    Prediction layers(const std::array<Flow,15>& votes,const std::array<Flow,15>& previous,
                      const Predictor& m,int j,unsigned coarse_mask) {
        auto mask=layer_mask(votes,previous);
        if(parallax && population(mask)<10) {
            auto possible=layer_mask(votes,previous,true);
            if(population(possible|mask)<10) return {};
            std::array<Flow,15> checked{};
            CameraCosts costs;
            for(int i=0;i<15;++i) if(possible&(1u<<i)) {
                auto v=votes[i];
                if(!heading(v,previous[i])) continue;
                int scale=!v.wide?1:(coarse_mask&(1u<<i))?8:4;
                const Field* guide=scale==1?m.frames:scale==4?mid:coarse;
                auto back=locate(guide[1-j][i],guide[j][i],scale,costs);
                ++inverse_checks;
                if(!v.agrees(back,-1,.45f*scale)) continue;
                ++inverse_valid;
                checked[i]=v;
            }
            mask|=layer_mask(checked,previous,true);
            used_reverse=population(mask)>=10;
        }
        const auto count=population(mask);
        if(count<10) return {};
        // Use the existing separate-layer projection. Never blend different
        // vectors or cross untrusted patches, even if the speeds are close.
        shifts={};
        for(int i=0;i<15;++i) if(mask&(1u<<i))
            shifts[i]=encode(.5f*votes[i].x,.5f*votes[i].y);
        return {0,0,mask|0x8000u|0x20000u,count};
    }
    // Two independent velocity tracks per region. These are motion layers,
    // not a game depth buffer. Only matched vectors enter the history.
    struct Track {
        Flow center{};
        unsigned hits=0;
        void age() {
            hits=(hits<<1)&63u;
            if(!hits) center={};
        }
        float distance(Flow v) const {
            if(!center.valid || !heading(v,center)) return 1000;
            float dx=v.x-center.x,dy=v.y-center.y;
            float margin=(v.wide||center.wide?1.75f:.7f)+.16f*std::min(v.speed(),center.speed());
            return (dx*dx+dy*dy)/(margin*margin);
        }
        void add(Flow v) {
            if(!hits) center=v;
            else {
                center.x+=.25f*(v.x-center.x);
                center.y+=.25f*(v.y-center.y);
                center.wide=v.wide;
            }
            hits|=1;
        }
    };
    struct Region {
        Track slow,fast;
        Flow update(Flow v,bool fixed) {
            if(fixed) { *this={}; return {}; }
            slow.age(); fast.age();
            if(!v.valid) return {};
            // Direction reversals invalidate old velocities. Keep a dormant
            // layer across a short occlusion but never render its stale vote.
            for(auto* t:{&slow,&fast})
                if(t->hits && t->center.x*v.x+t->center.y*v.y<=0) *t={};
            const float a=slow.distance(v),b=fast.distance(v);
            Track* t=a<=b?&slow:&fast;
            if(std::min(a,b)>1) {
                t=slow.hits<=fast.hits?&slow:&fast;
                *t={};
            }
            const Flow estimate=t->center;
            t->add(v);
            // The latest two matches must be consecutive. A newly revealed
            // surface cannot immediately borrow confidence from an old track.
            const bool confident=population(t->hits)>=3 && (t->hits&2u);
            if(fast.hits && (!slow.hits || slow.center.speed()>fast.center.speed()))
                std::swap(slow,fast);
            return confident?estimate:Flow{};
        }
    };
    bool tracking=false;
    std::array<Region,15> history{};
    Prediction tracked(const Predictor& m,int j,unsigned coarse_mask,unsigned fixed,
                       MotionAudit* audit) {
        using A=MotionAudit;
        // prior already contains the current vectors. Mask eligibility in the
        // velocity estimates so reverse rejection never mutates prior.
        std::array<Flow,15> estimate{};
        unsigned supported=0;
        for(int i=0;i<15;++i) {
            auto& h=history[i];
            estimate[i]=h.update(prior[i],(fixed&(1u<<i))!=0);
            if(audit && h.slow.hits && h.fast.hits) ++audit->tracks[A::Dual];
            supported+=estimate[i].valid;
        }
        if(audit) {
            audit->tracks[A::Regions]+=supported;
            audit->tracks[A::Mature]+=supported>=10;
        }
        if(base_support>=10 || supported<10) return {};
        auto mask=layer_mask(estimate,prior);
        if(population(mask)<10) return {};
        if(audit) ++audit->tracks[A::Clusters];
        const auto verified=reverse_mask(m,j,coarse_mask,mask,audit?&audit->tracks[A::Checks]:nullptr);
        if(verified!=mask) mask=layer_mask(estimate,prior,false,verified);
        const unsigned n=population(mask);
        if(n<10) return {};
        if(audit) ++audit->tracks[A::Recovered];
        return project(mask,n);
    }
    // First-order pinhole flow. In tile coordinates t is image-plane
    // translation at the center, k is squared tile width / focal length,
    // z is radial expansion, r is roll. Opposite patch centers cancel
    // the odd part, so two measured vectors determine a hypothesis.
    struct Lens {
        float tx,ty,z,r,k;
        static constexpr float x(int i) { return float(i%5-2); }
        static constexpr float y(int i) { return float(i/5-1)*(25.f/24.f); } // 2880 x 1800
        static Lens fit(const std::array<Flow,15>& f,int i,float k) {
            const auto a=f[i], b=f[14-i];
            const float u=x(i),v=y(i),d=u*u+v*v;
            const float mx=(a.x+b.x)*.5f,my=(a.y+b.y)*.5f;
            const float q=k*(u*mx+v*my)/(1+k*d);
            const float dx=(a.x-b.x)*.5f,dy=(a.y-b.y)*.5f;
            return {mx-u*q,my-v*q,(u*dx+v*dy)/d,(u*dy-v*dx)/d,k};
        }
        // Allow depth to change the local magnitude
        // within 2x, retaining heading and nearly the same scale in time.
        float depth_scale(int i,Flow a) const {
            const float u=x(i),v=y(i),radial=z+k*(u*tx+v*ty);
            const float dx=tx+u*radial-r*v,dy=ty+v*radial+r*u;
            const float dot=dx*a.x+dy*a.y;
            if(!a.valid || dot<=0 || std::abs(dx*a.y-dy*a.x)>.20f*dot) return 0;
            const float scale=dot/(dx*dx+dy*dy);
            return scale>=.5f && scale<=2.f?scale:0;
        }
        bool agrees(int i,Flow a) const {
            const float u=x(i),v=y(i),radial=z+k*(u*tx+v*ty);
            const float dx=tx+u*radial-r*v,dy=ty+v*radial+r*u;
            const float epsilon=(a.wide?1.35f:.55f)+.075f*a.speed();
            return a.valid && dx*a.x+dy*a.y>0 &&
                   (dx-a.x)*(dx-a.x)+(dy-a.y)*(dy-a.y)<=epsilon*epsilon;
        }
    };
    // No single isolated vote may borrow confidence from the other side
    // of a gap. The two anchors must also survive the reverse search.
    static unsigned neighborhood(unsigned bits) {
        unsigned keep=0;
        for(int i=0;i<15;++i) if(bits&(1u<<i)) {
            // Count up to two neighbors without wrapping across row boundaries.
            const unsigned row=(i%5==0?3u:i%5==4?24u:7u<<(i%5-1))<<(i/5*5);
            const unsigned neighbors=bits&(row|row<<5|row>>5)&~(1u<<i);
            if(neighbors&(neighbors-1)) keep|=1u<<i;
        }
        return keep;
    }
    static unsigned perspective_fit(const std::array<Flow,15>& votes,const std::array<Flow,15>& before,
                                    unsigned eligible,unsigned* peak=nullptr,bool scaled=false) {
        const unsigned available=population(eligible);
        unsigned best=0,n=9;
        for(int i=0;i<7;++i) {
            const unsigned pair=(1u<<i)|(1u<<(14-i));
            if((eligible&pair)!=pair) continue;
            for(float k:{0.f,.09f,.16f,.25f,.36f,.5f}) {
                const auto a=Lens::fit(votes,i,k), b=Lens::fit(before,i,k);
                unsigned bits=0,ceiling=available;
                for(int t=0;t<15;++t) if(eligible&(1u<<t)) {
                    if(scaled) {
                        const float k0=a.depth_scale(t,votes[t]), k1=b.depth_scale(t,before[t]);
                        if(k0 && k1 && std::abs(k0-k1)<=.22f*std::min(k0,k1)) bits|=1u<<t;
                    } else if(a.agrees(t,votes[t]) && b.agrees(t,before[t])) bits|=1u<<t;
                    // The diagnostic needs the exact peak even for failed fits.
                    if(!peak && !(bits&(1u<<t)) && --ceiling<=n) break;
                }
                const auto support=population(bits);
                if(peak) *peak=std::max(*peak,support);
                if(support<=n) continue;
                do {
                    const auto keep=neighborhood(bits);
                    if(keep==bits) break;
                    bits=keep;
                } while(population(bits)>n);
                const auto count=population(bits);
                if(count<=n || (bits&pair)!=pair) continue;
                best=bits;
                n=count;
                if(bits==eligible) return best;
            }
        }
        return best;
    }
    bool perspective=false,probe_scale=false,variable_depth=false;
    unsigned perspective_mask=0,depth_mask=0;
    unsigned perspective_support(const std::array<Flow,15>& votes,const std::array<Flow,15>& before,
                                 const Predictor& m,int j,unsigned coarse_mask,MotionAudit* audit) {
        unsigned eligible=0;
        for(int i=0;i<15;i++) if(votes[i].valid && heading(votes[i],before[i])) eligible|=1u<<i;
        if(population(eligible)<10) return 0;
        using A=MotionAudit;
        if(audit) ++audit->lens[A::Eligible];
        unsigned peak=0;
        unsigned mask=perspective_fit(votes,before,eligible,probe_scale?&peak:nullptr);
        depth_mask=0;
        if(probe_scale && audit) ++audit->rigid_peak[peak];
        if(!mask && (probe_scale || variable_depth)) {
            unsigned support=0;
            const auto extra=perspective_fit(votes,before,eligible,probe_scale?&support:nullptr,true);
            if(probe_scale && audit) ++audit->scaled_peak[support];
            if(!extra) return 0;
            if(audit) ++audit->scaled[0];
            auto good=extra&verified_bits;
            good|=reverse_mask(m,j,coarse_mask,extra&~searched,audit?&audit->scaled[1]:nullptr);
            // Refit after reverse rejection so neither lost anchors nor isolated
            // patches leak into the shader. Project only measured displacements.
            if(population(good)>=10) {
                const unsigned kept=extra==good?good:perspective_fit(votes,before,good,nullptr,true);
                if(kept && audit) ++audit->scaled[3];
                if(variable_depth) depth_mask=kept;
            }
            return 0;
        }
        if(!mask) return 0;
        if(audit) ++audit->lens[A::Fit];
        // Reuse completed reverse searches from this exact pair of guides.
        const unsigned cached=mask&searched;
        const auto fresh=reverse_mask(m,j,coarse_mask,mask&~searched,audit?&audit->lens[A::Search]:nullptr);
        const unsigned checked=fresh|(cached&verified_bits);
        if(audit) {
            audit->lens[A::Reused]+=population(cached);
            audit->lens[A::LensVerified]+=population(checked);
        }
        if(population(checked)<10) return 0;
        if(checked!=mask) mask=perspective_fit(votes,before,checked);
        if(mask && audit) ++audit->lens[A::Won];
        return mask;
    }
    unsigned searched=0,verified_bits=0;
    unsigned reverse_mask(const Predictor& m,int j,unsigned coarse_mask,unsigned mask,
                          uint64_t* counts) {
        if(perspective) searched|=mask;
        CameraCosts costs;
        for(int i=0;i<15;++i) {
            if(!(mask&(1u<<i))) continue;
            const int scale=!prior[i].wide?1:(coarse_mask&(1u<<i))?8:4;
            const Field* guide=scale==1?m.frames:scale==4?mid:coarse;
            const auto back=locate(guide[1-j][i],guide[j][i],scale,costs);
            if(counts) ++counts[0];
            if(!prior[i].agrees(back,-1,.45f*scale)) mask&=~(1u<<i);
            else if(counts) ++counts[1];
        }
        if(perspective) verified_bits|=mask;
        return mask;
    }
    Prediction project(uint32_t mask,unsigned n) {
        shifts={};
        for(int i=0;i<15;++i) if(mask&(1u<<i))
            shifts[i]=encode(.5f*prior[i].x,.5f*prior[i].y);
        return {0,0,mask|0x8000u|0x20000u,n};
    }
    // A flow measures displacement over an interval. Compare velocities
    // at interval midpoints before projecting a constant acceleration.
    // Fixed cadence is a separate hypothesis for a capped game when
    // capture timestamps jitter. Never mix clocks across one field.
    bool acceleration=false;
    std::array<Flow,15> older{};
    double older_dt=0;
    static bool consistent(Flow a,Flow b,Flow c,float t0,float t1,float t2) {
        if(!heading(a,b) || !heading(b,c) || !heading(a,c)) return false;
        const float r0=t1/t0,r2=t1/t2;
        const float ax=b.x-a.x*r0,ay=b.y-a.y*r0;
        const float bx=c.x*r2-b.x,by=c.y*r2-b.y;
        const float limit=(a.wide||b.wide||c.wide?3.f:1.4f)+.30f*b.speed();
        if(std::max({std::abs(ax),std::abs(ay),std::abs(bx),std::abs(by)})>limit) return false;
        const float ratio=(t1+t2)/(t0+t1);
        const float error=(a.wide||b.wide||c.wide?1.2f:.45f)+.08f*b.speed();
        return std::abs(bx-ratio*ax)<=error && std::abs(by-ratio*ay)<=error;
    }
    Prediction accelerated(const Predictor& m,int j,unsigned coarse_mask,
                           double dt,double prev,const std::array<Flow,15>& before,
                           MotionAudit* audit) {
        using A=MotionAudit;
        if(std::min({dt,prev,older_dt})<22 || std::max({dt,prev,older_dt})>45 ||
           std::abs(dt+prev+older_dt-100)>12) return {};
        if(audit) ++audit->accel[A::Triples];
        uint32_t measured=0,uniform=0;
        for(int i=0;i<15;i++) {
            auto a=older[i],b=before[i],c=prior[i];
            if(consistent(a,b,c,float(older_dt),float(prev),float(dt))) measured|=1u<<i;
            if(consistent(a,b,c,1,1,1)) uniform|=1u<<i;
        }
        if(audit) {
            audit->accel[A::Measured]+=population(measured);
            audit->accel[A::Uniform]+=population(uniform);
        }
        if(population(measured)<10 && population(uniform)<10) return {};
        // Preserve the old acceptance and all its vectors. Only try to
        // recover a rejected field, using one clock and one reverse search.
        auto group=[&](uint32_t bits) {
            if(population(bits)<10) return 0u;
            return layer_mask(prior,before,false,bits,&older);
        };
        const auto mt=group(measured),ut=uniform==measured?mt:group(uniform);
        const bool fixed=population(ut)>population(mt);
        unsigned mask=fixed?ut:mt;
        if(population(mask)<10) return {};
        if(audit) ++audit->accel[A::Spatial];
        const auto verified=reverse_mask(m,j,coarse_mask,mask,audit?&audit->accel[A::BackChecks]:nullptr);
        if(verified!=mask) mask=group(verified);
        const auto count=population(mask);
        if(count<10) return {};
        if(audit) ++audit->accel[fixed?A::FixedWins:A::TimedWins];
        // Project the current measured shift only. Acceleration is used
        // for confidence, never to push the image beyond observed motion.
        return project(mask,count);
    }
    // A capped renderer can make equal steps even if capture intervals
    // alternate by one display tick. Score that hypothesis on the exact
    // same vectors. Never substitute its result on the displayed path.
    void clock_probe(const Predictor& m,int j,unsigned coarse_mask,double dt,double prev,
                     const std::array<Flow,15>& votes,const std::array<Flow,15>& before,
                     MotionAudit& audit) {
        using A=MotionAudit;
        auto& c=audit.clock;
        std::array<Flow,15> equal{};
        for(int i=0;i<15;++i) {
            auto v=prior[i],p=before[i];
            const float tol=(v.wide||p.wide?2.f:.65f)+.19f*v.speed();
            if(v.agrees(p,1,tol) && v.x*p.x+v.y*p.y>0) equal[i]=v;
            c[A::RejectedToStable]+=equal[i].valid && !votes[i].valid;
            c[A::StableToRejected]+=!equal[i].valid && votes[i].valid;
        }
        const auto saved=shifts;
        auto fixed=consensus(equal);
        shifts=saved;
        const bool timed=base_support>=10,accepted=fixed.support>=10;
        ++c[A::Tested];
        c[A::Timed]+=timed;
        c[A::Equal]+=accepted;
        c[A::Both]+=accepted && timed;
        const bool skew=std::abs(dt-prev)>4;
        c[A::Skew]+=skew;
        c[A::SkewGain]+=skew && !timed && accepted;
        if(timed || !accepted || !skew || std::min(dt,prev)<23 || std::max(dt,prev)>44 ||
           std::abs(dt+prev-200./3)>10) return;
        for(int i=0;i<15;++i)
            if(!(fixed.mask&(1u<<i)) || !heading(equal[i],before[i])) equal[i]={};
        const auto mask=layer_mask(equal,before);
        if(population(mask)<10) return;
        ++c[A::Cluster];
        CameraCosts costs;
        for(int i=0;i<15;++i) {
            if(!(mask&(1u<<i))) { equal[i]={}; continue; }
            const int scale=!equal[i].wide?1:(coarse_mask&(1u<<i))?8:4;
            const Field* guide=scale==1?m.frames:scale==4?mid:coarse;
            const auto back=locate(guide[1-j][i],guide[j][i],scale,costs);
            if(!equal[i].agrees(back,-1,.45f*scale)) equal[i]={};
        }
        c[A::Verified]+=population(layer_mask(equal,before))>=10;
    }
    Prediction advance(Predictor& m,double ms,MotionAudit* audit=nullptr,bool probe=false) {
        const double dt=ms-m.stamp;
        const bool fresh=m.stamp>0 && dt>=12 && dt<=60;
        const float ratio=fresh && m.interval>0 ? float(dt/m.interval) : 0;
        const int j=m.index;
        std::array<Flow,15> votes{};
        std::array<Flow,15> extra{};
        bool new_vote=false;
        used_layers=used_reverse=false;
        depth_mask=perspective_mask=searched=verified_bits=0;
        inverse_checks=inverse_valid=0;
        unsigned coarse_mask=0, fixed=0;
        comparable=ratio>=.6f && ratio<=1.65f;
        using A=MotionAudit;
        if(audit) ++audit->intervals[!m.stamp?A::Reset:!fresh?A::Gap:!m.interval?A::Priming:
                                      comparable?A::Comparable:A::Irregular];
        valid=wide=stable=recovered=stationary=0;
        for(int i=0;i<15;i++) {
            Flow v{};
            auto reason=A::Stationary;
            if(fresh) {
                const auto& a=m.frames[j][i];
                const auto& b=m.frames[1-j][i];
                // A stationary foreground patch (including a HUD) vetoes
                // background motion even if the larger window sees a pan.
                const unsigned still=sad(a,b,0,0);
                if(still>=128) {
                    // Keep the three small search tables local to this tile.
                    // A retry only needs new samples for fractional positions.
                    CameraCosts fine,medium,coarse_costs;
                    v=locate_known(a,b,1,fine,still,reason);
                    if(!v.valid) v=locate(mid[j][i],mid[1-j][i],4,medium);
                    if(!v.valid) {
                        v=locate_known(coarse[j][i],coarse[1-j][i],8,coarse_costs,
                                       sad(coarse[j][i],coarse[1-j][i],0,0),reason);
                        coarse_mask|=1u<<i;
                    }
                    if(refine && !v.valid) {
                        auto& r=extra[i];
                        r=phase_vote(a,b,1,fine);
                        if(!r.valid) r=phase_vote(mid[j][i],mid[1-j][i],4,medium);
                        if(!r.valid) r=phase_vote(coarse[j][i],coarse[1-j][i],8,coarse_costs);
                        recovered+=r.valid;
                    }
                } else { ++stationary; fixed|=1u<<i; }
            }
            valid+=v.valid;
            wide+=v.wide;
            float tol=(v.wide||prior[i].wide?2.f:.65f)+.19f*v.speed();
            if(comparable && v.agrees(prior[i],ratio,tol)) {
                votes[i]=v;
                ++stable;
            }
            if(audit && comparable) {
                const Flow& p=prior[i];
                if(v.valid) reason=votes[i].valid?A::Stable:!p.valid?A::NoPrior:
                    v.x*p.x+v.y*p.y<=0?A::Reversal:v.wide!=p.wide?A::ScaleSwitch:A::Acceleration;
                ++audit->regions[reason];
            }
            if(refine) {
                const Flow now=v.valid ? v : extra[i];
                const Flow prev=prior[i].valid ? prior[i] : refined_prior[i];
                const float limit=(now.wide||prev.wide?2.f:.65f)+.19f*now.speed();
                refined_prior[i]=extra[i];
                extra[i]=comparable && now.agrees(prev,ratio,limit) ? now : Flow{};
                new_vote|=extra[i].valid && !votes[i].valid;
            }
            // Keep the previous displacement available for layer checks.
            // The rejected patch may not lend support on either interval.
            if(depth || probe || acceleration) extra[i]=prior[i];
            prior[i]=v;
        }
        const double previous_interval=m.interval;
        m.index=1-j;
        m.stamp=ms;
        m.interval=fresh?dt:0;
        auto out=consensus(votes);
        base_support=out.support;
        if(probe && comparable && audit) clock_probe(m,j,coarse_mask,dt,previous_interval,votes,extra,*audit);
        if(tracking) {
            if(!comparable) history={};
            Prediction candidate{};
            if(fresh) candidate=tracked(m,j,coarse_mask,fixed,audit);
            if(acceleration) {
                if(comparable && !candidate.mask && base_support<10 && valid>=10)
                    candidate=accelerated(m,j,coarse_mask,dt,previous_interval,extra,audit);
                // Rotate only vectors. The original compact images already
                // in the predictor suffice for the reverse check.
                older_dt=comparable?previous_interval:0;
                if(comparable) older=extra;
            }
            if(candidate.mask) { used_layers=true; return candidate; }
            if(perspective && acceleration && base_support<10 && stable>=10) {
                perspective_mask=perspective_support(votes,extra,m,j,coarse_mask,audit);
                const unsigned supported=perspective_mask|depth_mask;
                if(supported) {
                    used_layers=true;
                    return project(supported,population(supported));
                }
            }
        }
        // Never change the vectors or mask of an existing Auto prediction.
        if(depth && base_support<10 && stable>=10) {
            auto candidate=layers(votes,extra,m,j,coarse_mask);
            if(candidate.mask) { used_layers=true; return candidate; }
        }
        if(!depth && new_vote && base_support<10) {
            auto candidate=consensus(extra);
            if(candidate.support>=10) return candidate;
            // Restore even a below-threshold field for non-Auto callers.
            if(out.mask) consensus(votes);
            else shifts={};
        }
        return out;
    }
    Prediction consensus(const std::array<Flow,15>& votes) {
        shifts={};
        Prediction out;
        // Different depths may move at different rates in the same pan.
        // At a layer edge a straight line of three can support its endpoints
        // without borrowing votes across a stationary or occluded region.
        for(int i=0;i<15;i++) {
            auto v=votes[i];
            if(!v.valid) continue;
            auto aligned=[&](Flow b) {
                return v.x*b.x+v.y*b.y>0 && v.agrees(b,1,(v.wide||b.wide?2.f:1.f)+.32f*v.speed());
            };
            int neighbors=0;
            for(int k=0;k<15 && neighbors<2;k++) {
                int dx=k%5-i%5,dy=k/5-i/5;
                if(k==i || std::abs(dx)>1 || std::abs(dy)>1 || !aligned(votes[k])) continue;
                ++neighbors;
                if(k%5+dx>=0 && k%5+dx<5 && k/5+dy>=0 && k/5+dy<3 &&
                   aligned(votes[k*2-i])) ++neighbors;
            }
            if(neighbors<2) continue;
            ++out.support;
            out.mask|=1u<<i;
            shifts[i]=encode(.5f*v.x,.5f*v.y);
        }
        if(out.support<7) out.mask=0;
        // Bit 15 distinguishes the field from the original packed translation.
        if(out.mask) out.mask|=0x8000;
        return out;
    }
};

// Target a displayable midpoint relative to the *real Present*. The GPU
// takes roughly a millisecond to reconstruct. Reserving a small fraction
// of a refresh avoids placing the fill just before the earlier latch.
inline double deadline(double source,double present,double dt,double refresh) {
    const double ticks=std::max(1.,std::round(.5*dt/refresh));
    return std::min(source+std::min(26.,dt-4.),present+(ticks+.13)*refresh);
}

// A prediction is useful only if it can occupy an otherwise empty refresh.
// Keep submission IDs rather than guessing that the most recent Present
// has been displayed. Stats may skip IDs, especially with two presents per
// source. A new renderer owns a new history.
struct DisplayWindow {
    struct Entry { uint32_t id=0; double at=0; bool fill=false; };
    std::array<Entry,16> history{};
    uint32_t seen=0,refresh=0;
    double last_seen=0,period=0,previous=0;
    int ticks=0,steady=0,good=0,penalty=0;
    double late_gap=0,late_dt=0;
    bool rejoining=false;
    uint64_t draw=0;
    bool pending=false;
    double real_delay_ms=0, real_delay_ema=0;
    int clean_delay_streak=0, slip_delay_streak=0;
    bool delay_known=false, new_real_delay=false;
    // SyncQPCTime refers to SyncRefreshCount. Only extrapolate across
    // nearby refreshes of the 120 Hz lab timeline, including wrap.
    static double present_time(double sync,double ms,uint32_t sampled,uint32_t presented,double now) {
        if(!(sync>0 && sync<=now && ms>=8.2 && ms<=8.5)) return 0;
        const auto lag=uint32_t(sampled-presented);
        const auto lead=uint32_t(presented-sampled);
        if(lag>4 && lead>4) return 0;
        const double at=sync+(lag<=4 ? -double(lag) : double(lead))*ms;
        return at>0 && at<=now ? at : 0;
    }
    enum class Reason { Ready, Cadence, Pressure, Feedback, Warmup };
    void submitted(uint32_t id,double at,bool is_fill=false) { history[id%history.size()]={id,at,is_fill}; }
    void reset() { *this={}; }
    int unsupported=0, rest=0;
    void motion_result(bool usable) {
        if(usable) unsupported=0;
        else if(++unsupported>=7) {
            // Let the normal split path run between short rechecks of
            // a still, ambiguous or mostly occluded scene.
            unsupported=0;
            rest=5;
        }
    }
    bool prepare() const { return !rest && steady>=(rejoining?2:3) && good>=2 && penalty<=1 && !pending; }
    // Only reuse guides the real draw already requested. Protected flips
    // evaluate steady BEFORE observe increments it, so a guide at four
    // intervals is still history-only. Ordinary flips can already use it.
    bool prime_camera(double dt) const {
        return prepare() && ticks==4 && period>=8.2 && period<=8.5 &&
               !penalty && !rejoining && (steady==3 || (pressure_band && steady==4)) &&
               std::abs(dt-4*period)<.26*period;
    }
    bool prime(double dt) const {
        return rejoining && steady<2 && !pending && !rest && !penalty &&
               std::abs(dt-2*period)<.26*period;
    }
    Reason observe(double now,double dt,double ms,bool valid,uint32_t id,uint32_t vblank,
                   bool trial_two_ticks=false,bool recover=false,bool low_rate=false,double sync_ms=0) {
        new_real_delay=false;
        if(!(ms>=2 && ms<=50 && now>0 && dt>0 && dt<1000)) { reset(); return Reason::Warmup; }
        const int n=int(std::round(dt/ms));
        double gap=now-previous;
        const bool same=std::abs(period-ms)<.02 && ticks==n;
        // At two ticks DXGI had not yet confirmed the real image on
        // any of 610 attempts. Reserve that timing for explicit experiments.
        const bool regular=(n==4 || (trial_two_ticks && n==2) || (low_rate && n==5 && ms>=8.2 && ms<=8.5)) && dt<=45 && std::abs(dt-n*ms)<.26*ms &&
                           std::abs(gap-n*ms)<.43*ms;
        // One late capture can be followed by a short catch-up interval.
        // Check both clocks. A lost source, a rate change or a queue stall
        // must still pay the full acquisition cost. Never fill either gap.
        const bool clean=recover && trial_two_ticks && ms>=8.2 && ms<=8.5 &&
            std::abs(period-ms)<.02 && valid && !pending && !penalty && !rest;
        const bool paired=clean && late_gap>0 && gap>=.65*ms && dt>=.65*ms &&
            std::abs(late_gap+gap-4*ms)<.32*ms && std::abs(late_dt+dt-4*ms)<.32*ms;
        const bool late=clean && !regular && ticks==2 && steady>=8 && good>=4 &&
            gap>2.26*ms && gap<3.35*ms && dt>=1.74*ms && dt<3.35*ms;
        late_gap=late ? gap : 0;
        late_dt=late ? dt : 0;
        if(!clean || !regular || !same || steady>=5) rejoining=false;
        steady=regular && same ? std::min(12,steady+1) : 0;
        if(rest) --rest;
        if(!same) {
            good=unsupported=rest=0;
            clean_delay_streak=slip_delay_streak=0;
            delay_known=false;
            real_delay_ms=real_delay_ema=0;
        }
        previous=now;
        period=ms;
        ticks=n;
        // A real draw still executing when the next source arrives
        // leaves no dependable spare interval. Rebuild confidence on real work.
        if(pending) {
            penalty=4;
            clean_delay_streak=0;
        } else if(penalty) --penalty;
        const auto item=history[id%history.size()];
        if(!valid || !item.at || item.id!=id || now-item.at>dt+2.5*ms || item.at>now) {
            late_gap=0;
            rejoining=false;
            good=clean_delay_streak=0;
            return Reason::Feedback;
        }
        // A one-refresh catch-up can poll DXGI before it publishes the
        // next ID. An identical, recent observation is a baseline only.
        const bool unchanged=paired && id==seen && item.at==last_seen && vblank==refresh;
        if(!unchanged && (id==seen || item.at<=last_seen)) {
            late_gap=0;
            rejoining=false;
            good=clean_delay_streak=0;
            return Reason::Feedback;
        } else if(!unchanged) {
            if(last_seen>0) {
                const auto elapsed=item.at-last_seen;
                const double slip=double(uint32_t(vblank-refresh))*ms-elapsed;
                if(std::abs(slip)>1.35*ms) {
                    rejoining=false;
                    penalty=4;
                    good=clean_delay_streak=0;
                } else good=std::min(12,good+1);
            }
            if(!item.fill && sync_ms>0) {
                const double d=sync_ms-item.at;
                if(d>=0 && d<200) {
                    new_real_delay=true;
                    real_delay_ms=d;
                    real_delay_ema=delay_known ? (.7*real_delay_ema+.3*d) : d;
                    delay_known=true;
                    const double soft_lim=(ticks==2) ? 15.0 : 15.5;
                    const double hard_lim=(ticks==2) ? 16.5 : 17.75;
                    if(d<=soft_lim) {
                        clean_delay_streak=std::min(64,clean_delay_streak+1);
                        slip_delay_streak=0;
                    } else if(d>hard_lim) {
                        slip_delay_streak=std::min(64,slip_delay_streak+1);
                        clean_delay_streak=0;
                    } else {
                        clean_delay_streak=0;
                    }
                }
            }
            last_seen=item.at;
            seen=id;
            refresh=vblank;
        }
        if(paired && !penalty) {
            // Use this ID only as a baseline. Require three new
            // DXGI observations while rebuilding motion from scratch.
            ticks=2;
            steady=good=0;
            rejoining=true;
            return Reason::Cadence;
        }
        if(!regular) return Reason::Cadence;
        if(penalty) return Reason::Pressure;
        if(rest || steady<(rejoining?3:5) || good<3) return Reason::Warmup;
        return Reason::Ready;
    }
    // At 60 on 120 Hz DXGI usually reports the prior frame when we must
    // submit the midpoint. Require a recent advancing timeline, a retired
    // real draw and a vacant slot (the caller checks those last two).
    // An optional present between real images can add one to the ID gap.
    bool reserve(uint32_t real,uint32_t shown,double now) const {
        const auto prev=history[shown%history.size()];
        const auto current=history[real%history.size()];
        const uint32_t distance=real-shown;
        return ticks==2 && steady>=(rejoining?3:5) && good>=3 && !penalty && !pending &&
            distance>=1 && distance<=2 && real-seen>=distance && real-seen<=3 &&
            prev.id==shown && current.id==real && prev.at>0 && prev.at<current.at &&
            current.at-prev.at<=2.5*period && now>=current.at+period &&
            now<=current.at+1.43*period;
    }
    // Use existing whole-chip telemetry as a coarse load band, never as
    // evidence that a slot is free. Reset on capture or power recovery.
    bool pressure_band=false;
    bool fence_schedule(double watts) {
        pressure_band=watts>0 && watts>=(pressure_band ? 26. : 30.);
        return pressure_band;
    }
    // A protected flip cannot be replaced for two refreshes. While its
    // display ID is pending, admit only the immediately preceding frame
    // (or its fill) on a healthy timeline. Never infer a free DXGI slot.
    bool reserve_protected(uint32_t real,uint32_t shown,double now,double dt) const {
        const auto prev=history[shown%history.size()];
        const auto current=history[real%history.size()];
        const uint32_t distance=real-shown;
        return protect_real(dt) && distance>=1 && distance<=2 &&
            real-seen>=distance && real-seen<=3 && prev.id==shown &&
            current.id==real && !current.fill && prev.at>0 && prev.at<current.at &&
            current.at-prev.at<=4.5*period && now>=current.at && now<=current.at+2*period;
    }
    // Project the first post-fence vblank from a recent DXGI sample.
    // A timer wake is only a hint. The caller verifies the real ID again.
    double next_confirmation(double present,double ready,double sync) const {
        if(!(sync>0 && sync<=present && present-sync<=5*period &&
             ready>=present && period>=8.2 && period<=8.5 && ticks==4)) return 0;
        const double edge=sync+std::ceil((ready-sync)/period)*period;
        return edge+.75;
    }
    // Give DXGI one short chance to publish a protected flip. Never
    // roll into a second target refresh or use a guessed display ID.
    double retry_confirmation(uint32_t real,uint32_t shown,double now,double dt,double first) const {
        if(shown!=seen || real-shown!=1 || !reserve_protected(real,shown,now,dt)) return 0;
        const auto& item=history[real%history.size()];
        const double retry=first+1.5;
        return first>=item.at && now>=first && now<retry &&
               retry<=item.at+2*period ? retry : 0;
    }
    bool protect_real(double dt) const {
        return ticks==4 && steady>=5 && good>=3 && !pending && !penalty && !rest &&
            period>=8.2 && period<=8.5 && std::abs(dt-4*period)<.26*period;
    }
    // Lab only. Phase the existing interruptible wake from the DXGI clock,
    // never from a guess at when the preceding real frame was shown.
    double phase_target(double source,double present,double due,double sync,double lead) const {
        if (ticks!=4 || !(period>=8.2 && period<=8.5) || pending || penalty ||
            !(sync>0 && sync<=present && present-sync<=5*period)) return due;
        const double edge=sync+std::ceil((due-sync)/period)*period;
        const double wake=edge-lead;
        // Only spend slack, leaving room for the slowest non-cubic fill.
        if (!(wake>due && wake-due<=.75*period &&
              wake+7.6<source+4*period && wake<=source+26.)) return due;
        return wake;
    }
    // The target is an integer number of refreshes after the real image.
    // Preserve the original upper bound and reserve time for a fresh input.
    double target(double source,double present,double dt,bool ground=false,bool advance=false) const {
        // Under graphics load leave more execution time for the projection.
        // The real ID must already be confirmed for a four-tick interval.
        if(advance && ground && ticks==4)
            return std::min(deadline(source,present,dt,period),present+1.42*period);
        // The two-tick lab path must still wait one full refresh. Aim a
        // quarter millisecond beyond it to leave room for the extra draw.
        if(ground && ticks==2)
            return std::min(deadline(source,present,dt,period),present+1.03*period);
        return std::min(deadline(source,present,dt,period),
                        present+(ticks/2+.13)*period);
    }
};

// Reuse existing DXGI observations on four-tick sources. Skipped
// IDs prove neither success nor failure. Unsigned deltas allow wrap.
struct PlacementGuard {
    uint32_t fill=0, base=0, middle=0;
    bool armed=false, saw_fill=false;
    int strikes=0, cooldown=0, level=0;
    enum Grade { None, Centered, Uneven, Unknown };
    void arm(uint32_t id,uint32_t refresh) {
        fill=id;
        base=refresh;
        armed=true;
        saw_fill=false;
    }
    Grade observe(uint32_t id,uint32_t refresh) {
        if(!armed) return None;
        const uint32_t distance=id-fill;
        if(distance>=0x80000000u) return None;
        if(!distance) {
            middle=refresh;
            saw_fill=true;
            return None;
        }
        armed=false;
        if(distance!=1 || !saw_fill) return Unknown;
        if(middle-base==2 && refresh-middle==2) {
            strikes=level=0;
            return Centered;
        }
        if(++strikes>=3) {
            cooldown=15<<level;
            level=std::min(2,level+1);
            strikes=0;
        }
        return Uneven;
    }
    bool skip() {
        if(!cooldown) return false;
        --cooldown;
        return true;
    }
};

struct PowerGate {
    static constexpr double kOffWatts = overlay_extras::PowerBandLimits::kOffWatts;
    static constexpr double kHardOffWatts = overlay_extras::PowerBandLimits::kHardOffWatts;
    static constexpr double kOnWatts = overlay_extras::PowerBandLimits::kOnWatts;
    static constexpr int kCoolSamplesNeeded = overlay_extras::PowerBandLimits::kCoolSamplesNeeded;
    static constexpr double kMinOnMs = overlay_extras::PowerBandLimits::kMinOnMs;
    static constexpr double kStaleMs = overlay_extras::PowerBandLimits::kStaleMs;
    enum Hold { Supply = 0, Telemetry = 1, Thermal = 2, Ceiling = 3, Rearm = 4, Ready = 5 };

    bool limited = false;
    double power_sample = 0.0;
    double armed_at = 0.0;
    int cool_samples = 0;
    bool has_rearmed = false;
    bool strict_ceiling = false;

    static Hold classify_static(int ac, double watts, double stamp, double now, bool hot) {
        if (ac != 1) return Supply;
        if (!(stamp > 0 && watts > 0 && now >= stamp && now - stamp < kStaleMs)) return Telemetry;
        if (hot) return Thermal;
        return watts >= kOffWatts ? Ceiling : Rearm;
    }

    Hold evaluate(int ac, double watts, double stamp, double now, bool hot) {
        if (ac != 1) return Supply;
        if (!(stamp > 0 && watts > 0 && now >= stamp && now - stamp < kStaleMs)) return Telemetry;
        if (hot) {
            limited = true;
            cool_samples = 0;
            power_sample = stamp;
            return Thermal;
        }
        if (!limited) {
            if (watts >= kHardOffWatts) {
                limited = true;
                cool_samples = 0;
                power_sample = stamp;
                return Ceiling;
            }
            if (watts >= kOffWatts) {
                // Keep ON for a minimum on-time after a cool rearm to suppress rapid oscillation.
                if (!strict_ceiling && has_rearmed && now >= armed_at && (now - armed_at) < kMinOnMs)
                    return Ready;
                limited = true;
                cool_samples = 0;
                power_sample = stamp;
                return Ceiling;
            }
            return Ready;
        }
        if (stamp != power_sample) {
            power_sample = stamp;
            cool_samples = (watts < kOnWatts) ? (cool_samples + 1) : 0;
            if (cool_samples >= kCoolSamplesNeeded) {
                limited = false;
                cool_samples = 0;
                armed_at = now;
                has_rearmed = true;
                return Ready;
            }
        }
        return watts >= kOffWatts ? Ceiling : Rearm;
    }

    template <class BudgetT>
    bool bypass(BudgetT& budget, int ac, double watts, double stamp, double now, bool hot,
                Hold* reason_out = nullptr) {
        const Hold h = evaluate(ac, watts, stamp, now, hot);
        if (reason_out) *reason_out = h;
        if (h == Ready) return false;
        budget.blocked = true;
        if (h == Thermal || h == Ceiling)
            budget.quiet = std::max(budget.quiet, 12);
        return true;
    }
};

struct Budget {
    int debt=0, quiet=0, spare=0;
    bool economy=false;
    // Start with a fused graphics submission. Only split when several
    // intervals leave room for a proxy interrupt and a later refresh.
    int slow=0;
    bool split_for_motion=false;
    void cadence(double period) {
        if(period>22 && period<=60) slow=std::min(4,slow+1);
        else if(period<=20 || period>60) slow=std::max(0,slow-2);
        if(slow==4) split_for_motion=true;
        if(!slow) split_for_motion=false;
    }
    bool blocked=false;
    // Decide before capturing so a power-limited player can return the real
    // surface on the normal Overlap schedule. Recheck power after Present.
    bool power_bypass(int ac,double watts,double age,bool hot) {
        if(hot || watts>=PowerGate::kOffWatts) {
            quiet=std::max(quiet,12);
            blocked=true;
        }
        return ac!=1 || !(watts>0 && watts<PowerGate::kOffWatts && age>=0 && age<PowerGate::kStaleMs) || hot;
    }
    bool recovering() const { return !blocked && quiet>0 && quiet<=3; }
    double previous_source=0;
    // A busy graphics queue vetoes optional work. Do not change model, rate,
    // game priority, thermal limits or explicitly selected polling settings.
    void observe(double period,double work,double refresh,double age,bool hot,double watts,
                 bool soft_power_allowed=false) {
        const bool room=period>22 && period<=60 && work>0 && work<.7*period;
        spare=room ? std::min(8,spare+1) : std::max(0,spare-3);
        if(spare==8) economy=true;
        if(!room || spare==0) economy=false;
        const bool power_bad=hot || (!soft_power_allowed && watts>=PowerGate::kOffWatts);
        // A short counter can also be pinned at three by a 120 Hz source
        // on a 120 Hz screen. Never prewarm until the veto actually clears.
        blocked=power_bad || refresh<=0 || period<1.85*refresh || period>60 ||
                age>std::min(.35*period,refresh);
        if(blocked) {
            quiet=std::max(quiet,power_bad ? 12 : 3);
        } else if(quiet) --quiet;
    }
    void missed() {
        debt=std::min(4,debt+1);
        quiet=std::max(quiet,1<<debt);
    }
    void success() { debt=std::max(0,debt-1); }
};
// One decision per capture, shared by the guide, queue and neural worker.
// Do not change a user's model, inference cadence, quality or thermal limit.
struct Governor {
    enum State { Power, Recovery, Base, Cruise, Fill, Count };
    enum Mode { Full = 0, Economy = 1, Coast = 2, Recover = 3, ModeCount = 4 };
    enum TransitionReason {
        TrNone = 0,
        TrPower,
        TrThermal,
        TrDelaySlip,
        TrPlacementMiss,
        TrBacklog,
        TrCadence,
        TrHeadroom,
        TrRecovered,
        TrCount
    };
    enum class DegradePolicy { Off, Taper, DirectCoast, Steady };
    struct Decision {
        State state;
        bool guides, fuse, economy;
        Mode mode = Full;
        bool allow_fill = true, fast_only = false, allow_fresh_wait = true;
        TransitionReason changed_reason = TrNone;
        int recovered_frames = 0;
    };
    int headroom=0, refusals=0;
    // Reserve enough time for optional GPU work before the next source.
    // Offscreen 2880x1800 p95 costs rounded up, with a small dispatch margin.
    static double draw_cost(bool uniform,bool cubic,bool vertical,bool separate=false) {
        if(!uniform && !separate) return cubic ? 8.8 : 7.6;
        return !cubic ? (uniform ? 5.4 : 5.6) : vertical ? 7.9 : 6.5;
    }
    bool can_finish(double elapsed,double interval,bool uniform,bool cubic,bool vertical,
                    bool separate=false,double extra_margin=0) const {
        return elapsed>=0 && elapsed+draw_cost(uniform,cubic,vertical,separate)+extra_margin<interval;
    }
    double dynamic_queue_margin(const DisplayWindow& w) const {
        if(!w.delay_known) return 0;
        const double baseline=(w.ticks==2) ? 13.0 : 13.5;
        return std::max(0.,w.real_delay_ema-baseline);
    }
    void refused(Budget& budget) {
        if(++refusals>=3) { budget.missed(); refusals=0; }
    }
    using Hold = PowerGate::Hold;
    static constexpr Hold Supply = PowerGate::Supply;
    static constexpr Hold Telemetry = PowerGate::Telemetry;
    static constexpr Hold Thermal = PowerGate::Thermal;
    static constexpr Hold Ceiling = PowerGate::Ceiling;
    static constexpr Hold Rearm = PowerGate::Rearm;
    static constexpr Hold Ready = PowerGate::Ready;
    static Hold hold(int ac,double watts,double stamp,double now,bool hot) {
        return PowerGate::classify_static(ac,watts,stamp,now,hot);
    }
    PowerGate power_gate;
    bool limited=false, fuse_short=false;
    Mode mode=Coast;
    int coast_frames=0, recover_frames=0, placement_misses=0, recover_span=0;
    bool placement_tripped=false;
    std::array<uint64_t,ModeCount> mode_frames{};
    std::array<uint64_t,TrCount> reason_counts{};
    uint64_t transitions=0, rejected_work=0, missed_real_deadlines=0;
    uint64_t recovery_episodes=0, recovery_frames_total=0;
    void set_mode(Mode next,TransitionReason reason,Decision* out=nullptr) {
        if(next==mode) return;
        if(next!=Coast && next!=Recover && (mode==Recover || recover_span>0)) {
            ++recovery_episodes;
            const int span=std::max(1,recover_span);
            recovery_frames_total+=uint64_t(span);
            if(out) out->recovered_frames=span;
            recover_span=0;
        }
        if(mode!=Coast && next==Coast) {
            coast_frames=0;
            recover_span=0;
        }
        ++transitions;
        if(reason>TrNone && reason<TrCount) {
            ++reason_counts[size_t(reason)];
            if(out) out->changed_reason=reason;
        }
        mode=next;
    }
    void note_placement(PlacementGuard::Grade g) {
        if(g==PlacementGuard::Centered) placement_misses=0;
        else if(g==PlacementGuard::Uneven) placement_misses=std::min(8,placement_misses+1);
    }
    bool note_real_delay(const DisplayWindow& w) {
        if(!w.new_real_delay) return false;
        const double hard_lim=(w.ticks==2) ? 16.5 : 17.75;
        if(w.real_delay_ms>hard_lim) {
            ++missed_real_deadlines;
            return true;
        }
        return false;
    }
    // A slow source can afford two guide samples while a recent display
    // slip is clearing. No new draw, CPU wake or confirmation credit.
    static bool rebuild(const DisplayWindow& w,const Budget& b,double dt,double work) {
        return (w.ticks==4 || w.ticks==5) && w.period>=8.2 && w.period<=8.5 &&
            !w.pending && !w.rest && w.steady>=2 && w.good>=1 && w.penalty<=3 &&
            !b.blocked && b.quiet<=2 && work>0 && work<.70*dt &&
            std::abs(dt-w.ticks*w.period)<.26*w.period &&
            (w.penalty>1 || w.good<2 || w.steady<3 || b.quiet);
    }
    Decision plan(Budget& budget,const DisplayWindow& w,int ac,double watts,
                  double stamp,double now,bool hot,double dt,double work,bool low_rate=false) {
        // Require two distinct readings below kOnWatts to rearm after a kOffWatts trip,
        // plus kMinOnMs after rearm to suppress rapid oscillation.
        const Hold gate=power_gate.evaluate(ac,watts,stamp,now,hot);
        limited=power_gate.limited;
        if(gate!=Ready) {
            if(gate==Thermal || gate==Ceiling) {
                budget.quiet=std::max(budget.quiet,12);
                budget.blocked=true;
            }
            headroom=0;
            return {Power,false,false,false};
        }
        if(low_rate && rebuild(w,budget,dt,work)) return {Recovery,true,false,false};
        if(w.prime(dt) && budget.quiet<=3) return {Recovery,true,false,false};
        const bool pressure=w.pending || w.penalty>1 || budget.quiet>0;
        const bool room=!pressure && dt>22 && dt<=60 && work>0 && work<.70*dt;
        headroom=room ? std::min(8,headroom+1) : 0;
        const bool eco=headroom==8;
        if(pressure) return {Recovery,budget.recovering() && w.prepare(),false,false};
        // Gate work on the current interval as well as the previous forecast.
        const bool cadence=(w.ticks==2 || w.ticks==4 || (low_rate && w.ticks==5)) && w.period>=8.2 && w.period<=8.5 &&
            std::abs(dt-w.ticks*w.period)<.26*w.period;
        if(!cadence || !w.prepare()) return {eco ? Cruise : Base,false,false,eco};
        // With little inference slack the proxy must start before the real
        // draw. Fuse only short jobs, with hysteresis around the cutoff.
        if(!(work>0) || work>=.85*dt) fuse_short=false;
        else if(work<.75*dt) fuse_short=true;
        return {Fill,true,w.ticks==2 && fuse_short,eco};
    }
    Decision plan_degrade(Budget& budget,const DisplayWindow& w,int ac,double watts,
                          double stamp,double now,bool hot,double dt,double work,
                          DegradePolicy policy,bool low_rate=false) {
        if(policy==DegradePolicy::Off) return plan(budget,w,ac,watts,stamp,now,hot,dt,work,low_rate);
        Decision res{Power,false,false,false,Coast,false,false,false};
        const bool steady=policy==DegradePolicy::Steady;
        power_gate.strict_ceiling=steady;
        const Hold gate=power_gate.evaluate(ac,watts,stamp,now,hot);
        limited=power_gate.limited;
        if(gate!=Ready) {
            if(gate==Thermal || gate==Ceiling) {
                budget.quiet=std::max(budget.quiet,12);
                budget.blocked=true;
            }
            headroom=recover_frames=placement_misses=0;
            set_mode(Coast,gate==Thermal ? TrThermal : TrPower,&res);
            ++coast_frames;
            ++mode_frames[Coast];
            return res;
        }
        const bool cadence=(w.ticks==2 || w.ticks==4 || (low_rate && w.ticks==5)) &&
            w.period>=8.2 && w.period<=8.5 && std::abs(dt-w.ticks*w.period)<.26*w.period;
        if(!cadence) {
            headroom=recover_frames=placement_misses=0;
            placement_tripped=false;
            set_mode(Coast,TrCadence,&res);
            ++coast_frames;
            ++mode_frames[Coast];
            res.state=Base;
            return res;
        }
        const double soft_lim=(w.ticks==2) ? 15.0 : 15.5;
        const double hard_lim=(w.ticks==2) ? 16.5 : 17.75;
        const bool soft_slip=w.delay_known && w.real_delay_ms>soft_lim;
        // The short half of a confirmed 3+1 pair starts a three-frame
        // cadence hold in Budget::observe. Prime only during its countdown.
        // Keep all actual draw, age, power and retirement vetoes in place.
        const bool paired=steady && w.rejoining && w.ticks==2 && w.steady<=2 &&
            w.good>=w.steady && !w.pending && !w.rest && !w.penalty &&
            !placement_tripped && !placement_misses && !soft_slip &&
            (budget.quiet==0 || budget.quiet+w.steady==3);
        const bool backlog=w.pending || w.penalty>1 || (budget.quiet>0 && !paired);
        const bool hard_slip=w.delay_known && w.real_delay_ms>hard_lim;
        const bool place_hard=placement_misses>=2;
        const bool place_soft=placement_misses==1;
        if(place_hard) placement_tripped=true;
        const bool headroom_clean=!backlog && !soft_slip && !place_hard && (!w.delay_known || w.clean_delay_streak>=3);
        const bool room=!backlog && dt>22 && dt<=60 && work>0 && work<.70*dt;
        headroom=room ? std::min(8,headroom+1) : 0;
        const bool eco=headroom==8;
        if(backlog || hard_slip || place_hard) {
            recover_frames=0;
            if(place_hard) {
                placement_tripped=true;
                placement_misses=0;
            }
            set_mode(Coast,backlog ? TrBacklog : hard_slip ? TrDelaySlip : TrPlacementMiss,&res);
            ++coast_frames;
            ++mode_frames[Coast];
            res.state=Recovery;
            return res;
        }
        // An isolated late/short pair already passed the two-clock test.
        // Rebuild guides during the mandatory observation window rather
        // than starting another full cooldown. Never fill either odd gap.
        if(paired) {
            if(w.steady<2 || w.good<2) {
                recover_frames=0;
                ++recover_span;
                set_mode(Recover,TrHeadroom,&res);
                ++mode_frames[Recover];
                return {Recovery,true,false,false,Recover,false,false,false,res.changed_reason,res.recovered_frames};
            }
            if(mode==Recover && recover_span>=2 && w.prepare()) {
                // The current display still has to pass observe(), the
                // real-draw fence, slot and the latest-source checks.
                set_mode(Full,TrRecovered,&res);
                recover_frames=0;
            }
        }
        if(mode==Coast) {
            ++coast_frames;
            if(coast_frames>=(placement_tripped ? 8 : 4) && headroom_clean && w.steady>=2 && w.good>=1) {
                if(placement_tripped) {
                    placement_misses=0;
                    placement_tripped=false;
                }
                recover_frames=0;
                ++recover_span;
                set_mode(Recover,TrHeadroom,&res);
                ++mode_frames[Recover];
                res={Recovery,true,false,false,Recover,false,false,false,res.changed_reason,res.recovered_frames};
                return res;
            }
            ++mode_frames[Coast];
            res.state=Base;
            return res;
        }
        if(mode==Recover) {
            ++recover_span;
            if(soft_slip) {
                recover_frames=0;
                set_mode(Coast,TrDelaySlip,&res);
                ++coast_frames;
                ++mode_frames[Coast];
                res.state=Recovery;
                return res;
            }
            ++recover_frames;
            if(recover_frames>=2 && w.prepare() && (!w.delay_known || w.clean_delay_streak>=5)) {
                placement_misses=0;
                coast_frames=0;
                set_mode((policy!=DegradePolicy::DirectCoast && place_soft) ? Economy : Full,TrRecovered,&res);
            } else {
                ++mode_frames[Recover];
                res={Recovery,true,false,false,Recover,false,false,false,res.changed_reason,res.recovered_frames};
                return res;
            }
        }
        if(!w.prepare()) {
            recover_frames=0;
            set_mode(w.steady>=2 && w.good>=1 ? Recover : Coast,TrCadence,&res);
            if(mode==Recover) ++recover_span;
            else ++coast_frames;
            ++mode_frames[mode];
            res={mode==Recover ? Recovery : Base,mode==Recover,false,false,mode,false,false,false,res.changed_reason,res.recovered_frames};
            return res;
        }
        const bool want_economy=soft_slip || place_soft || refusals>=1;
        if(policy==DegradePolicy::DirectCoast) {
            if(soft_slip || place_soft || refusals>=2) {
                recover_frames=0;
                set_mode(Coast,soft_slip ? TrDelaySlip : place_soft ? TrPlacementMiss : TrHeadroom,&res);
                ++coast_frames;
                ++mode_frames[Coast];
                res.state=Recovery;
                return res;
            }
        } else {
            if(mode==Full && want_economy) {
                set_mode(Economy,soft_slip ? TrDelaySlip : place_soft ? TrPlacementMiss : TrHeadroom,&res);
            } else if(mode==Economy && !soft_slip && !place_soft && refusals==0 &&
                      (!w.delay_known || w.clean_delay_streak>=4)) {
                set_mode(Full,TrRecovered,&res);
            }
        }
        if(!(work>0) || work>=.85*dt) fuse_short=false;
        else if(work<.75*dt) fuse_short=true;
        ++mode_frames[mode];
        if(mode==Economy) return {Fill,true,false,eco,Economy,true,true,false,res.changed_reason,res.recovered_frames};
        return {Fill,true,w.ticks==2 && fuse_short,eco,Full,true,false,true,res.changed_reason,res.recovered_frames};
    }
};
} // namespace slipstream
