#pragma once
#include "regional_motion.hpp"
#include <cstddef>

namespace hexen {
// Count distinct completed capture pairs, never swap-chain slots, so redraws
// cannot advance cadence or the model. Only the capture thread owns this state.
enum class Rate { Full=1, Half=2, Quarter=4, Adaptive=0, AdaptiveHalf=3 };
inline const char* rate_name(Rate rate) {
    switch (rate) {
    case Rate::Half: return "half";
    case Rate::Quarter: return "quarter";
    case Rate::Adaptive: return "adaptive";
    case Rate::AdaptiveHalf: return "adaptive-half";
    default: return "full";
    }
}
struct EffectClock {
    Rate mode=Rate::Full;
    double previous=0, sent=0, reset_at=0, cut_at=0;
    int interval=1, pending=0, calm=0;
    double period=0;
    bool saturated=false;
    bool urgent=false;
    double deferred_at=0, refined_at=0;
    int recovery=0;

    // Only the skipped capture is eligible for optional motion inference.
    // Duplicate captures and redraws cannot submit another batch.
    bool claim_warp(double stamp) {
        if(mode!=Rate::AdaptiveHalf || stamp<=0 || stamp!=deferred_at || stamp<=refined_at) return false;
        refined_at=stamp;
        return true;
    }

    bool take(double stamp,float change,Rate requested,double work=0) {
        if (!(stamp>0) || stamp<=previous || !std::isfinite(stamp)) return false;
        if(previous && change>.32f) cut_at=stamp;
        const bool reset=!previous || requested!=mode || stamp-previous>150 || change>.32f;
        if(reset) {
            reset_at=stamp;
            calm=pending=recovery=0;
            deferred_at=refined_at=0;
            interval=1;
            period=0;
            saturated=false;
        } else {
            const double dt=std::clamp(stamp-previous,4.,100.);
            period=period ? .875*period+.125*dt : dt;
        }
        previous=stamp;
        mode=requested;
        if(mode==Rate::AdaptiveHalf) {
            // One fresh correction then one warp on steady motion. Refresh
            // through a cut, failed match or large change and its successor.
            if(urgent || change>.12f) recovery=2;
            saturated=period>0 && work>0 && work>=period*(saturated?1.72:1.92);
            interval=reset || recovery || saturated ? 1 : 2;
            if(recovery) --recovery;
        } else if(mode==Rate::Adaptive) {
            if(urgent || change>.12f) { interval=1; calm=0; }
            else if(change>.035f) { interval=2; calm=0; }
            else if(++calm>=8) { interval=4; calm=8; }
            // When inference already takes the whole interval, keeping the
            // mailbox fresh costs no extra inferences. Hysteresis avoids
            // oscillation when the source rate fluctuates around this limit.
            saturated=period>0 && work>0 && work>=(saturated?.86:.96)*period*interval;
            if(saturated) interval=1;
        } else interval=int(mode);
        // Even quarter rate must not hold a moving scene indefinitely at low FPS.
        bool offer=reset || urgent || ++pending>=interval || stamp-sent>=120;
        if(offer) { sent=stamp; pending=0; urgent=false; }
        deferred_at=offer?0:stamp;
        return offer;
    }
};

// Causal two-keyframe prediction. Each key is real, never a previous
// prediction. Align both to the observed guide, then estimate a bounded
// change along the line between the two colors. A reversal can interpolate
// back towards the older correction. Large unexplained changes use neither
// a new slope nor a stale surface. Alignment and visibility are independent.
class EffectPredictor {
    std::vector<float> guide_, key_, prior_, old_, output_;
    double last_=0, gap_=0;
    int width_=0, height_=0, dx_=0, dy_=0;
    bool usable_=false;
public:
    void clear() { last_=gap_=0; usable_=false; }
    const std::vector<float>& apply(const std::vector<float>& guide,const std::vector<float>& edit,
                                   int w,int h,double stamp,double target,const float* now,int dx,int dy) {
        if(!(stamp>0) || !(target>=stamp) || !std::isfinite(target) || w<96 || h<64 ||
           w>4096 || h>4096 || guide.size()!=size_t(w)*h*3 || edit.size()!=guide.size() ||
           !now || dx<=-w || dx>=w || dy<=-h || dy>=h) {
            clear();
            return edit;
        }
        if(stamp<last_ || w!=width_ || h!=height_) clear();
        if(last_!=stamp) {
            gap_=stamp-last_;
            usable_=last_ && gap_>=4 && gap_<=150 &&
                RegionGuard::recover(guide_.data(),guide.data(),w,h,dx_,dy_);
            prior_.swap(guide_); old_.swap(key_);
            guide_=guide; key_=edit;
            width_=w; height_=h; last_=stamp;
        }
        if(!usable_ || target==stamp || target-stamp>150) return edit;
        const float advance=.25f*float(std::min(1.,(target-stamp)/gap_));
        output_=edit;
        const int x0=std::max({0,dx_,-dx}), x1=w+std::min({0,dx_,-dx});
        const int y0=std::max({0,dy_,-dy}), y1=h+std::min({0,dy_,-dy});
        for(int y=y0;y<y1;++y) {
            for(int x=x0;x<x1;++x) {
                const int i=3*(y*w+x), j=i-3*(dy_*w+dx_), n=i+3*(dy*w+dx);
                float cross=0, observed=0, trend=0;
                for(int k=0;k<3;++k) {
                    const float a=guide[i+k]-prior_[j+k], b=now[n+k]-guide[i+k];
                    cross+=a*b;
                    observed+=b*b;
                    trend+=a*a;
                }
                // Regularization suppresses quantization noise and flat fields.
                if(!(observed<.008f && trend<.008f && trend>.00002f)) continue;
                const float t=cross/(trend+.0003f);
                const float residual=observed-t*cross;
                const float confidence=std::max(0.f,1-residual*500.f);
                const float gain=confidence*std::clamp(t,-.55f,advance);
                for(int k=0;k<3;++k) {
                    const float slope=std::clamp(edit[i+k]-old_[j+k],-.025f,.025f);
                    output_[i+k]=std::clamp(edit[i+k]+gain*slope,-1.f,1.f);
                }
            }
        }
        return output_;
    }
};
// Host composition has a current proxy already. Sample the same lattice as
// Hybrid before ownership of the proxy transfers to the producer.
struct HostCadence {
    EffectClock clock;
    EffectPredictor prediction;
    std::vector<float> samples;
    void reset() { clock={}; prediction.clear(); samples.clear(); }
    bool defer(const std::vector<float>& grid,int w,int h,double stamp,Rate rate,double work=0) {
        if (rate==Rate::Full || w<16 || h<16 || grid.size()!=size_t(w)*h*3) {
            reset();
            return false;
        }
        if(clock.previous>=stamp) return false;
        samples.resize(size_t((w+10)/11)*((h+8)/9)*3);
        int n=0;
        float change=0;
        for(int y=4;y<h;y+=9)
            for(int x=4+y%5;x<w;x+=11) {
                const float* rgb=grid.data()+3*(y*w+x);
                float diff=0;
                for(int k=0;k<3;++k) {
                    diff+=std::abs(samples[n]-rgb[k]);
                    samples[n++]=rgb[k];
                }
                change+=std::min(.5f,diff);
            }
        const bool send=clock.take(stamp,3*change/n,rate,work);
        if(clock.reset_at==stamp) prediction.clear();
        return !send;
    }
};
} // namespace hexen
