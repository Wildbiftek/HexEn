#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cmath>
#include <cstdint>

namespace hexen {
enum class PairPolicy { Off, Auto, Always, Cadence, Predictive };

constexpr bool extended_cadence(PairPolicy policy) {
    return policy==PairPolicy::Cadence || policy==PairPolicy::Predictive;
}

// Window capture timing. Whole-display and duplication paths use system pacing.
constexpr bool fast_capture(int policy,bool sync,bool monitor,bool duplication) {
    return !monitor && !duplication && (policy==2 || ((policy==1 || policy==3 || policy==4) && !sync));
}

// Existing saved values 0..2 select System, Async only and Always.
constexpr bool adaptive_window(int policy) { return policy==3 || policy==4; }
constexpr bool conserve_power(int policy,int ac) {
    return policy==4 || (policy==3 && ac==0); // Unknown power keeps full rate.
}

// Count actual arrivals, never redraws or synthesized frames. Changing the WGC
// minimum in place keeps the window, effect history and last good frame alive.
// The exit threshold must be below the reduced rate to prevent oscillation.
struct WindowPacing {
    double start=0, last=0;
    int frames=0, high=0;
    bool limited=false;
    bool observe(double now,bool save) {
        if (!save || !last || now<=last || now-last>150) {
            start=last=now;
            frames=high=0;
            return limited=false;
        }
        last=now;
        ++frames;
        const double elapsed=now-start;
        if (elapsed<750) return limited;
        const double hz=1000.*frames/elapsed;
        start=now;
        frames=0;
        if (limited) {
            if (hz<45) limited=false;
        } else {
            high=hz>=90 ? high+1 : 0;
            if (high>=2) {
                limited=true;
                high=0;
            }
        }
        return limited;
    }
};

// Cached edits and display-only redraws consume no new inference. A mixed
// pair with a cached first pass contributes only the second graph's work.
struct SyncWork {
    unsigned inferences=0;
    double ms=0, gop=0;
    void add(double elapsed,double executed_gop) {
        if (elapsed<=0) return;
        ++inferences;
        ms+=elapsed;
        gop+=executed_gop;
    }
    double hz(double window_ms) const { return window_ms>0 ? 1000.*inferences/window_ms : 0.; }
    double mean_ms() const { return inferences ? ms/inferences : 0.; }
    double mean_gop() const { return inferences ? gop/inferences : 0.; }
};

// Worker-owned live rates. A sequence can be presented repeatedly or rejected
// first and accepted later. Preserve the last displayed ID across rate windows.
struct DeliveryWindow {
    double start=0, last=0;
    uint64_t accepted_seq=0;
    bool async=false;
    unsigned delivered=0, fresh=0, rejected=0;
    double fps=0, fresh_hz=0, rejected_pct=0;

    bool observe(double now,bool asynchronous,bool success,bool suppressed,uint64_t seq,bool computed) {
        if (!last || now<=last || now-last>=600 || async!=asynchronous) {
            *this={};
            start=last=now;
            async=asynchronous;
        }
        last=now;
        if (success) {
            ++delivered;
            if (suppressed) ++rejected;
            else if (!async || (seq && seq!=accepted_seq)) {
                accepted_seq=seq;
                if (computed) ++fresh;
            }
        }
        if (now-start<500) return false;
        const double hz=1000./(now-start);
        fps=delivered*hz;
        fresh_hz=fresh*hz;
        rejected_pct=delivered ? 100.*rejected/delivered : 0.;
        start=now;
        delivered=fresh=rejected=0;
        return true;
    }
};

// Host clock only. Keep stamps on the correction through producer swaps,
// including repeated display of one publication. Live ends at Present return,
// headless replay ends at the completion of composition.
struct DeliveryTiming {
    double source=0, queued=0, started=0, published=0, taken=0;
    // Host-side graph execution intervals. A skipped pass has no interval.
    double first_begin=0, first_end=0, second_begin=0, second_end=0;
    struct Parts {
        double prepare, pending, producer, ready, display;
        double age() const { return prepare+pending+producer+ready+display; }
    };
    bool split(double end,Parts& out) const {
        if(!(source>0 && queued>=source && started>=queued && published>=started &&
             taken>=published && end>=taken && std::isfinite(end))) return false;
        out={queued-source,started-queued,published-started,taken-published,end-taken};
        return true;
    }
};

// Count recent scene mismatches on the display side. A single rejected frame
// shouldn't reduce inference throughput during a smooth pan.
struct RejectionHistory {
    int score = 0;
    bool active = false;
    bool observe(bool accepted) {
        score = std::clamp(score + (accepted ? -1 : 2), 0, 12);
        if (score >= 6) active = true;
        if (!score) active = false;
        return active;
    }
};

// Producer-only prediction. A two-pass correction finishing shortly before the
// next input can use that input without missing its next display opportunity.
struct CorrectionCadence {
    double period = 0, capture = 0, work = 0;
    uint64_t seq = 0;
    int preset = -1;
    unsigned stable = 0, cooldown = 0;

    // Producer-owned estimates. Queue delay stops when the display thread
    // publishes its input, independent of when the producer picks it up.
    double duration=0, deviation=0, preparation=0, credit=0;
    unsigned samples=0;
    void completed(double cost,double prepare) {
        if(!(cost>0 && cost<200 && prepare>=0 && prepare<12)) {
            samples=0;
            credit=0;
            return;
        }
        if(!samples) {
            duration=cost;
            deviation=0;
            preparation=prepare;
        } else {
            deviation+=.25*(std::abs(cost-duration)-deviation);
            duration+=.25*(cost-duration);
            preparation+=.25*(prepare-preparation);
        }
        samples=std::min(8u,samples+1);
        // At most 1 ms of requested waiting per 12 ms of useful work
        // over a long run. Debit actual sleep, including late wake-ups.
        credit=std::min(5.5,credit+cost/12);
    }
    void waited(double actual,bool hit) {
        credit=std::max(-5.5,credit-actual);
        if(!hit) cooldown=9;
    }

    double predicted_wait_ms(uint64_t pending,double stamp,int index,double now) const {
        if(cooldown || samples<4 || stable<3 || index!=preset || pending<=seq ||
           pending-seq>7 || !(period>0 && work>0 && now>=stamp)) return 0;
        const double phaseError=std::abs((stamp-capture)-(pending-seq)*period);
        if(phaseError>1.0 || deviation>1.0 || std::abs(duration-work)>2.0) return 0;
        const double next=stamp+period;
        const double until=next+preparation-now;
        if(until<=0 || until>std::min(4.5,period*.45) || now-stamp<.5*period) return 0;
        // Only trade an old pending frame for the next one when both
        // predictions fall before the same source boundary. Reserve margin
        // for jitter and the handoff back to the display thread.
        const double bound=std::max(duration,work)+std::max(.55,2*deviation)+phaseError;
        const double ticks=std::ceil((now+duration-next)/period);
        // In the two-interval case partial waiting reduced throughput without
        // improving p95 age. Leave that case to the explicit cadence policy.
        // Also avoid aiming at a boundary too slow for ~30 deliveries/s.
        if(ticks<3 || ticks*period>34.0 || preparation+bound>ticks*period) return 0;
        const double timeout=until+.8;
        return timeout<=credit ? timeout : 0;
    }

    void submitted(uint64_t next, double stamp, int index, bool extended=false) {
        const double dt = next > seq ? (stamp - capture) / double(next - seq) : 0;
        if (index != preset || !seq || next <= seq || next - seq > (extended ? 8u : 3u) ||
            dt < (extended ? 6.5 : 8.) || dt > 25 || (period && std::abs(dt - period) > 1.5)) {
            period = 0;
            stable = 0;
            samples=0;
            credit=0;
        } else {
            period = period ? period * 0.75 + dt * 0.25 : dt;
            stable = std::min(4u, stable + 1);
        }
        capture = stamp;
        seq = next;
        preset = index;
        if (cooldown) --cooldown;
    }

    // A slow graph can span several capture intervals. If the next input
    // is nearly ready, take that one instead of starting with an old image.
    // Bound the throughput cost and skip waits after a gap or a missed wake.
    double fresh_wait_ms(uint64_t pending, double stamp, int index, double now) const {
        if (cooldown || stable < 3 || index != preset || pending <= seq ||
            pending - seq > 7 || !(period > 0 && work > 0 && now >= stamp)) return 0;
        const auto elapsed = pending - seq;
        const double goal = (elapsed + 1) * period;
        const double budget = std::min({4.5, period * .48, goal * .125});
        if (std::abs(stamp - capture - elapsed * period) > 1.25 ||
            work < goal - budget || work > goal - .35) return 0;
        const double left = stamp + period - now;
        if (left < -.65 || left > budget) return 0;
        return std::min(5.5, left + 1.1);
    }

    double wait_ms(uint64_t pending, double stamp, int index, double now) const {
        if (cooldown || stable < 3 || index != preset || pending != seq + 1 ||
            work < 1.68 * period || work > 1.98 * period ||
            std::abs(stamp - capture - period) > 1.5 || now < stamp)
            return 0;
        const double left = stamp + period - now;
        if (left < -0.5 || left > std::min(5.0, period * 0.32)) return 0;
        return std::min(5.5, left + 0.85);
    }
};

// Display thread only. Estimate the period from real captures. A diagnostic
// redraw or an additional presentation is never a new input sample.
struct SlowCapture {
    double last=0, period=0;
    void capture(double now) {
        const double dt=now-last;
        if (!last || dt<=0 || dt>100) period=0;
        else period=period ? .75*period+.25*dt : dt;
        last=now;
    }

    // Allow one check 25 ms after the original source dispatch. Capture
    // notifications can interrupt this timer at any point.
    int remaining(double now) const {
        if (period<24 || now<last || now-last>=25) return 0;
        return int(std::ceil(25-(now-last)));
    }
};
} // namespace hexen
