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
inline void camera_costs(const Patch& a,const Patch& b,unsigned (&cost)[289]) {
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
                vst1q_u32(cost+17*y+x+j,vpaddlq_u16(vpaddq_u16(ab,cd)));
            }
        }
        cost[17*y+16]=sad(a,b,8,y-8);
    }
#else
    for(int i=0;i<289;++i) cost[i]=sad(a,b,i%17-8,i/17-8);
#endif
}
inline Flow locate(const Patch& a,const Patch& b,int scale) {
    const unsigned still=sad(a,b,0,0);
    if(still<128) return {};
    unsigned cost[17*17],first=~0u;
    camera_costs(a,b,cost);
    for(unsigned d:cost) first=std::min(first,d);
    if(first>128*9 || first*4+64>=still*3) return {};
    const int k=int(std::find(cost,cost+289,first)-cost);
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
    bool delay_known=false;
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
    bool prime(double dt) const {
        return rejoining && steady<2 && !pending && !rest && !penalty &&
               std::abs(dt-2*period)<.26*period;
    }
    Reason observe(double now,double dt,double ms,bool valid,uint32_t id,uint32_t vblank,
                   bool trial_two_ticks=false,bool recover=false,bool low_rate=false,double sync_ms=0) {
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
                if (has_rearmed && now >= armed_at && (now - armed_at) < kMinOnMs)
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
    enum class DegradePolicy { Off, Taper, DirectCoast };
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
        if(!w.delay_known) return false;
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
        const bool backlog=w.pending || w.penalty>1 || budget.quiet>0;
        const bool hard_slip=w.delay_known && w.real_delay_ms>hard_lim;
        const bool soft_slip=w.delay_known && w.real_delay_ms>soft_lim;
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
                set_mode((policy==DegradePolicy::Taper && place_soft) ? Economy : Full,TrRecovered,&res);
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
