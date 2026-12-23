#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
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
inline Flow locate(const Patch& a,const Patch& b,int scale) {
    const unsigned still=sad(a,b,0,0);
    if(still<128) return {};
    unsigned cost[17*17],first=~0u;
    int k=0;
    for(int i=0;i<289;i++) {
        const unsigned d=sad(a,b,i%17-8,i/17-8);
        cost[i]=d;
        if(d<first) { first=d; k=i; }
    }
    if(first>128*9 || first*4+64>=still*3) return {};
    for(int i=0;i<289;i++)
        if(cost[i]*4<=first*5+96 && (std::abs(i%17-k%17)>1 || std::abs(i/17-k/17)>1))
            return {};
    auto refine=[&](int pos,int stride) {
        if(!first || !pos || pos==16) return 0.f;
        float left=float(cost[k-stride]-first), right=float(cost[k+stride]-first);
        return .5f*(left-right)/std::max(1.f,left+right);
    };
    const bool wide=scale>1;
    Flow v{scale*(k%17-8+refine(k%17,1)),scale*(k/17-8+refine(k/17,17)),true,wide};
    if(v.speed()<(wide?.5f*scale:.7f) || (first>64 && (k%17==0 || k%17==16 || k/17==0 || k/17==16)))
        return {};
    return v;
}

struct Camera {
    Field mid[2]{},coarse[2]{};
    std::array<Flow,15> prior{};
    std::array<uint32_t,16> shifts{};
    unsigned valid=0,wide=0,stable=0;
    static uint32_t encode(float dx,float dy) {
        return uint16_t(std::lround(dx*64)) | (uint32_t(uint16_t(std::lround(dy*64)))<<16);
    }
    Prediction advance(Predictor& m,double ms) {
        const double dt=ms-m.stamp;
        const bool fresh=m.stamp>0 && dt>=12 && dt<=60;
        const float ratio=fresh && m.interval>0 ? float(dt/m.interval) : 0;
        const int j=m.index;
        std::array<Flow,15> votes{};
        shifts={};
        valid=wide=stable=0;
        for(int i=0;i<15;i++) {
            Flow v{};
            if(fresh) {
                const auto& a=m.frames[j][i];
                const auto& b=m.frames[1-j][i];
                // A stationary foreground patch (including a HUD) vetoes
                // background motion even if the larger window sees a pan.
                if(sad(a,b,0,0)>=128) {
                    v=locate(a,b,1);
                    if(!v.valid) v=locate(mid[j][i],mid[1-j][i],4);
                    if(!v.valid) v=locate(coarse[j][i],coarse[1-j][i],8);
                }
            }
            valid+=v.valid;
            wide+=v.wide;
            float tol=(v.wide||prior[i].wide?2.f:.65f)+.19f*v.speed();
            if(ratio>=.6f && ratio<=1.65f && v.agrees(prior[i],ratio,tol)) {
                votes[i]=v;
                ++stable;
            }
            prior[i]=v;
        }
        m.index=1-j;
        m.stamp=ms;
        m.interval=fresh?dt:0;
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
    struct Entry { uint32_t id=0; double at=0; };
    std::array<Entry,16> history{};
    uint32_t seen=0,refresh=0;
    double last_seen=0,period=0,previous=0;
    int ticks=0,steady=0,good=0,penalty=0;
    uint64_t draw=0;
    bool pending=false;
    enum class Reason { Ready, Cadence, Pressure, Feedback, Warmup };
    void submitted(uint32_t id,double at) { history[id%history.size()]={id,at}; }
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
    bool prepare() const { return !rest && steady>=3 && good>=2 && penalty<=1 && !pending; }
    Reason observe(double now,double dt,double ms,bool valid,uint32_t id,uint32_t vblank,
                   bool trial_two_ticks=false) {
        if(!(ms>=2 && ms<=50 && now>0 && dt>0 && dt<1000)) { reset(); return Reason::Warmup; }
        const int n=int(std::round(dt/ms));
        double gap=now-previous;
        const bool same=std::abs(period-ms)<.02 && ticks==n;
        // At two ticks DXGI had not yet confirmed the real image on
        // any of 610 attempts. Reserve that timing for explicit experiments.
        const bool regular=(n==4 || (trial_two_ticks && n==2)) && dt<=45 && std::abs(dt-n*ms)<.26*ms &&
                           std::abs(gap-n*ms)<.43*ms;
        steady=regular && same ? std::min(12,steady+1) : 0;
        if(rest) --rest;
        if(!same) good=unsupported=rest=0;
        previous=now;
        period=ms;
        ticks=n;
        // A real draw still executing when the next source arrives
        // leaves no dependable spare interval. Rebuild confidence on real work.
        if(pending) penalty=4;
        else if(penalty) --penalty;
        const auto item=history[id%history.size()];
        if(!valid || !item.at || item.id!=id || now-item.at>dt+2.5*ms || item.at>now) {
            good=0;
            return Reason::Feedback;
        }
        if(id==seen || item.at<=last_seen) {
            good=0;
            return Reason::Feedback;
        } else {
            if(last_seen>0) {
                const auto elapsed=item.at-last_seen;
                const double slip=double(uint32_t(vblank-refresh))*ms-elapsed;
                if(std::abs(slip)>1.35*ms) {
                    penalty=4;
                    good=0;
                } else good=std::min(12,good+1);
            }
            last_seen=item.at;
            seen=id;
            refresh=vblank;
        }
        if(!regular) return Reason::Cadence;
        if(penalty) return Reason::Pressure;
        if(rest || steady<5 || good<3) return Reason::Warmup;
        return Reason::Ready;
    }
    // The target is an integer number of refreshes after the real image.
    // Preserve the original upper bound and reserve time for a fresh input.
    double target(double source,double present,double dt) const {
        return std::min(deadline(source,present,dt,period),
                        present+(.5*ticks+.13)*period);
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
        if(hot || watts>=45) {
            quiet=std::max(quiet,12);
            blocked=true;
        }
        return ac!=1 || !(watts>0 && watts<45 && age>=0 && age<3000) || hot;
    }
    bool recovering() const { return !blocked && quiet>0 && quiet<=3; }
    double previous_source=0;
    // A busy graphics queue vetoes optional work. Do not change model, rate,
    // game priority, thermal limits or explicitly selected polling settings.
    void observe(double period,double work,double refresh,double age,bool hot,double watts) {
        const bool room=period>22 && period<=60 && work>0 && work<.7*period;
        spare=room ? std::min(8,spare+1) : std::max(0,spare-3);
        if(spare==8) economy=true;
        if(!room || spare==0) economy=false;
        // A short counter can also be pinned at three by a 120 Hz source
        // on a 120 Hz screen. Never prewarm until the veto actually clears.
        blocked=hot || watts>=45 || refresh<=0 || period<1.85*refresh || period>60 ||
                age>std::min(.35*period,refresh);
        if(blocked) {
            quiet=std::max(quiet,hot || watts>=45 ? 12 : 3);
        } else if(quiet) --quiet;
    }
    void missed() {
        debt=std::min(4,debt+1);
        quiet=std::max(quiet,1<<debt);
    }
    void success() { debt=std::max(0,debt-1); }
};
} // namespace slipstream
