"""Exercise the actual worker policy without a device or model."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from scripts.benchmark_sustained_session import verify_replay_mode


class CorrectionCadenceTests(unittest.TestCase):
    def test_arms_fail_closed(self):
        report = dict(config=dict(sync_mode=False, local_motion=True, temporal_reprojection=True),
                      overall=dict(suppressed_edits=5), async_handoff=dict(local_motion_frames=1))
        with self.assertRaisesRegex(RuntimeError, "cadence"):
            verify_replay_mode("pair_auto",report)
        for arm,policy in (("pair_predictive","predictive"),("pair_cadence","cadence"),("pair_auto","auto"),("pair_control","off"),("pair_fresh","fresh")):
            report["config"]["pair_policy"] = policy
            verify_replay_mode(arm,report)
            with self.assertRaisesRegex(RuntimeError, "cadence"):
                verify_replay_mode("pair_control" if arm!="pair_control" else "pair_auto",report)

    def test_worker_policy(self):
        # This standalone header probe needs a host compiler. On Windows x64,
        # prefer MinGW's matched compiler and STL over a separate LLVM/MSVC pair.
        compiler = shutil.which("g++" if os.name == "nt" else "c++")
        if not compiler and os.name == "nt":
            from scripts.run_universal_overlay import COMPILER
            compiler = COMPILER if COMPILER.is_file() else None
        if not compiler:
            self.skipTest("C++17 compiler unavailable")
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp)/"test.cpp"
            exe = Path(tmp)/"test.exe"
            source.write_text("""
#include "correction_cadence.hpp"
#include "thermal_pacing.hpp"
#include "vk_correction_pacing.hpp"
#include <cassert>
int main() {
    using namespace overlay_extras;
    using V=hexen::VkSelectionBudget;
    assert(V::timeout(1,80,40)==V::normal_ns);
    assert(V::timeout(4,8,0)==V::normal_ns);
    assert(V::timeout(4,90,25)==1000000);
    assert(V::timeout(4,40,0)==5000000);
    assert(V::timeout(4,2,40)==15000000);
    assert(V::timeout(4,250,10)==V::normal_ns);
    hexen::VkPresentSchedule pace;
    pace.input(200);
    assert(!pace.budget(200));
    for(int f=1;f<=8;++f) pace.input(200+32*f);
    pace.lastPick=450;
    assert(pace.budget(456)==8);
    assert(!pace.budget(477));
    assert(!pace.align(456,464));
    pace.clock(456,8,7);
    assert(pace.align(456,464)>4 && pace.align(456,464)<6);
    assert(!pace.align(456,460));
    assert(!pace.pulse(456,456));
    pace.clock(456,8,4);
    assert(pace.pulse(456,456)>1.5 && pace.pulse(456,456)<1.7);
    assert(!pace.pulse(456,459));
    assert(!pace.align(720,727));
    assert(!pace.forecast(456,456));
    pace.credit(16);
    pace.credit(16);
    assert(pace.forecast(456,456)>2 && pace.forecast(456,456)<3);
    assert(!pace.forecast(456,460));
    assert(!pace.forecast(486,486));
    pace.clock(456,0,3);
    assert(!pace.align(456,464));
    pace.input(900);
    assert(!pace.budget(900) && !pace.refresh);
    for(int f=1;f<=8;++f) pace.input(900+8*f);
    pace.lastPick=963;
    pace.clock(964,8,6);
    assert(!pace.budget(964) && !pace.align(964,972));
    pace.input(963);
    assert(!pace.budget(963) && !pace.refresh && !pace.lastPick);
    hexen::VkAdmission gate;
    assert(!gate.hold_ms(110,75,17,true));
    gate.selected=100;
    assert(!gate.hold_ms(110,90,17,false));
    assert(!gate.hold_ms(110,70,17,false));
    assert(!gate.hold_ms(130,70,17,true,true));
    gate.submitted=105;
    assert(gate.hold_ms(110,70,17,false)==4.25);
    assert(gate.hold_ms(110,70,17,false,true)==4.25);
    assert(!gate.hold_ms(110,105,17,true,true));
    assert(gate.hold_ms(130,105,20,true)==12);
    assert(!gate.hold_ms(300,240,20,true));
    assert(!gate.hold_ms(120,105,0,true));
    hexen::VkQueuePolicy queues;
    double queueTime=0;
    queues.configure(true,true);
    auto sweep=[&](int frames) {
        for(int i=0;i<frames;++i) {
            const bool second=queues.current==1;
            queueTime+=second?28:35;
            queues.observe(queueTime,second?32:45,true,second || i%2);
        }
    };
    sweep(130);
    assert(queues.current==1 && queues.tried==7);
    queues.configure(false,false);
    sweep(140);
    assert(queues.current==0 && queues.tried==1);
    queues.configure(false,true);
    sweep(133);
    assert(queues.current==2 && queues.tried==5);
    queues.observe(queueTime+500,72,false,false);
    assert(queues.tried==0);
    hexen::VkAdmission forecast;
    forecast.selection(100);
    forecast.selection(140);
    forecast.submitted=118;
    assert(!forecast.predict(145,80,17));
    for(int i=0;i<8;++i) forecast.delivery(i*40+1,i*40+30);
    assert(forecast.predict(145,80,17)==3.);
    assert(!forecast.predict(145,118,17));
    assert(!forecast.predict(163,80,17));
    assert(forecast.predict(176,100,17)==5.);
    assert(!forecast.predict(176,118,17));
    forecast.outcome(false);
    assert(!forecast.predict(145,80,17));
    assert(!forecast.predict(145,80,17));
    assert(forecast.predict(145,80,17)==3.);
    forecast.outcome(true);
    assert(!forecast.misses && !forecast.cooldown);
    forecast.selection(500);
    assert(!forecast.samples && !forecast.period);
    ThermalPacingGovernor guard;
    for(int i=0;i<30;++i) {
        guard.consumed(1,false,true,0);     // priming / held
        guard.consumed(1,true,false,6);     // partial
        guard.consumed(1,false,true,30);    // no new edit
    }
    assert(guard.baseline_samples==0);
    for(int i=0;i<30;++i) guard.consumed(1,true,true,15.5);
    assert(guard.baseline_samples==12 && guard.cold_qnn_ms==15.5);
    assert(guard.evaluate(0,25,1,15.5).state==ThermalState::Cool);
    assert(guard.relative_rate_caps==false);
    guard.relative_rate_caps=true;
    assert(std::abs(guard.evaluate(2000,21,0,15.5).cap_npu_hz-(1000.0/15.5)*0.85)<1e-6);
    guard.evaluate(4000,29,0,15.5);
    assert(std::abs(guard.evaluate(6000,29,0,15.5).cap_npu_hz-(1000.0/15.5)*0.65)<1e-6);
    guard.relative_rate_caps=false;
    assert(guard.evaluate(6500,29,0,15.5).cap_npu_hz==45);
    guard.relative_rate_caps=true;
    guard.consumed(2,true,true,9);
    assert(guard.baseline_samples==1 && guard.cold_qnn_ms==9);
    assert(guard.evaluate(8000,23,0,9).cap_npu_hz==45);
    assert(guard.evaluate(10000,23,0,9).cap_npu_hz==60);
    guard.evaluate(12000,21,1,9);
    assert(guard.evaluate(14000,21,1,9).cap_npu_hz==0);
    for(int i=0;i<60;++i) guard.consumed(2,true,true,12);
    guard.evaluate(16000,22,1,12);
    guard.evaluate(18000,22,1,12);
    assert(guard.evaluate(20000,22,1,12).cap_npu_hz==45);
    guard.reset();
    guard.evaluate(0,48,1,0);
    guard.evaluate(2000,48,1,0);
    assert(guard.evaluate(4000,48,1,0).cap_npu_hz==45);

    for (double hz : {60.,90.,120.,144.}) {
        const double period=1000/hz;
        hexen::RefreshPhase phase;
        double target=0;
        phase.clock(100,100+period,period);
        for(int i=0;i<14;i++) {
            phase.selection(101+i*period);
            phase.completed(4,1.98*period);
        }
        double start=101+13.2*period;
        const double delay=phase.delay(start,4,target);
        assert(delay>.0 && delay<=1.5);
        assert(std::abs(target-(start+2.8*period))<1.e-6);
        assert(start+delay+phase.work < target);
        assert(phase.delay(start,5,target)==0 && !target);
        assert(phase.delay(start+2*period,4,target)==0);
        phase.selection(start+3*period);
        assert(phase.delay(start+3*period,4,target)==0);
        phase.clock(start,start,0);
        assert(!phase.period);
    }

    assert(!hexen::fast_capture(0,false,false,false));
    assert(hexen::fast_capture(1,false,false,false));
    assert(!hexen::fast_capture(1,true,false,false));
    assert(hexen::fast_capture(2,true,false,false));
    for (int mode : {3,4}) {
        assert(hexen::fast_capture(mode,false,false,false));
        assert(!hexen::fast_capture(mode,true,false,false));
    }
    assert(hexen::conserve_power(3,0));
    assert(!hexen::conserve_power(3,1));
    assert(!hexen::conserve_power(3,255));
    assert(hexen::conserve_power(4,1));
    assert(!hexen::conserve_power(1,0));
    hexen::DeliveryTiming timing{2,5,6,31,37};
    hexen::DeliveryTiming::Parts parts{};
    assert(timing.split(40,parts) && parts.age()==38 && parts.prepare==3 && parts.pending==1);
    assert(parts.producer==25 && parts.ready==6 && parts.display==3);
    assert(timing.split(56,parts) && parts.display==19 && parts.age()==54);
    assert(!timing.split(36,parts));
    timing.queued=7;
    assert(!timing.split(56,parts));
    hexen::WindowPacing pacing;
    double now=0;
    auto feed=[&](int count,double step,bool save=true){
        for(int i=0;i<count;++i) pacing.observe(now+=step,save);
        return pacing.limited;
    };
    assert(!feed(300,8,false));     // AC
    assert(!feed(200,16));          // ~60 Hz never downshifts
    assert(!feed(95,8));            // one burst
    assert(feed(210,8));            // sustained ~125 Hz
    assert(feed(260,16.67));        // 60 Hz cap is stable
    assert(!feed(52,33));           // recover on a slow scene
    assert(feed(340,8));
    assert(!feed(1,8,false));       // plugged back in
    assert(feed(210,8));
    assert(!feed(1,300));           // idle break
    assert(!feed(1,-1));            // clock discontinuity
    for (int mode : {0,1,2,3,4}) {
        assert(!hexen::fast_capture(mode,false,true,false));
        assert(!hexen::fast_capture(mode,false,false,true));
    }
    hexen::SyncWork work;
    work.add(0,500);
    assert(work.mean_ms()==0 && work.hz(500)==0 && work.mean_gop()==0);
    work.add(30,600);  // both passes
    work.add(20,400);  // pass one cached
    work.add(0,600);   // both cached
    assert(work.hz(500)==4 && work.mean_ms()==25 && work.mean_gop()==500);
    hexen::DeliveryWindow rates;
    assert(!rates.observe(1,true,true,true,1,true));    // stale publication
    assert(!rates.observe(101,true,true,false,1,true)); // first accepted use
    assert(!rates.observe(201,true,true,false,1,true)); // repeated display
    assert(!rates.observe(301,true,false,false,2,true));// not presented
    assert(!rates.observe(401,true,true,false,2,false));// cached computation
    assert(rates.observe(501,true,true,false,3,true));
    assert(rates.fps==10 && rates.fresh_hz==4 && rates.rejected_pct==20);
    assert(rates.observe(1001,true,true,false,3,true));
    assert(rates.fps==2 && rates.fresh_hz==0 && rates.rejected_pct==0);
    assert(!rates.observe(1101,false,true,false,0,true)); // Sync restarts window
    assert(rates.observe(1601,false,true,false,0,true));
    assert(rates.fresh_hz==4);
    assert(!rates.observe(2601,false,true,false,0,true));
    assert(rates.fps==0 && rates.fresh_hz==0);
    hexen::FencePackWindow window;
    for(int i=0;i<4;i++) {
        assert(window.open());
        window.observe(false);
    }
    for(int i=0;i<512;i++) {
        assert(!window.open());
        window.observe(false);
    }
    window.observe(true);
    assert(window.open());
    window.observe(false);
    window.observe(true);
    assert(window.misses==0);
    hexen::SlowCapture slow;
    assert(slow.remaining(0)==0);
    for(int i=1;i<=25;++i) {
        slow.capture(i*8.);
        assert(slow.remaining(i*8.+1)==0);
    }
    for(int i=1;i<=8;++i) slow.capture(200.+35*i);
    assert(slow.remaining(480.)==25);
    assert(slow.remaining(487.2)==18);
    assert(slow.remaining(505.)==0);
    assert(slow.remaining(479.)==0);
    for(int i=1;i<=8;++i) slow.capture(480.+16*i);
    assert(slow.remaining(609.)==0);
    slow.capture(1000.);
    assert(slow.remaining(1001.)==0);
    hexen::RejectionHistory cuts;
    assert(!cuts.observe(false));
    assert(!cuts.observe(false));
    assert(cuts.observe(false));
    assert(cuts.observe(true));
    for (int i=0;i<12;++i) cuts.observe(true);
    assert(!cuts.active);
    hexen::CorrectionCadence c;
    c.work=30;
    for (int i=1;i<=4;++i) {
        c.submitted(i,16.67*i,7);
        if (i<4) assert(c.wait_ms(i+1,16.67*(i+1),7,c.capture+30)==0);
    }
    const double stamp=16.67*5;
    assert(c.wait_ms(5,stamp,7,97)>3 && c.wait_ms(5,stamp,7,97)<=5.5);
    assert(c.wait_ms(6,stamp,7,97)==0);
    assert(c.wait_ms(5,stamp,8,97)==0);
    assert(c.wait_ms(5,stamp,7,110)==0);
    c.work=14;
    assert(c.wait_ms(5,stamp,7,97)==0);
    c.work=42;
    assert(c.wait_ms(5,stamp,7,97)==0);
    c.work=30;
    c.cooldown=2;
    assert(c.wait_ms(5,stamp,7,97)==0);
    c.submitted(6,100.0,7);
    assert(c.stable>=3);
    c.submitted(7,180,7);
    assert(!c.stable);
    c.submitted(8,196,8);
    assert(!c.stable);
    // 30 ms service on a 120 Hz input. Just under four frame intervals.
    hexen::CorrectionCadence prediction;
    for(int i=1;i<=5;++i) {
        prediction.submitted(i*4,i*4*8.33,8,true);
        prediction.work=30.1;
        prediction.completed(prediction.work,.4);
    }
    const double queued=23*8.33;
    auto delay=[&] {return prediction.predicted_wait_ms(23,queued,8,queued+5.4);};
    assert(delay()>3 && delay()<=5.5);
    assert(prediction.predicted_wait_ms(23,queued,9,queued+5.4)==0); // new preset
    assert(prediction.predicted_wait_ms(23,queued+1.5,8,queued+5.4)==0); // source jitter
    assert(prediction.predicted_wait_ms(23,queued,8,queued+9)==0); // missed boundary
    prediction.waited(4,true);
    assert(delay()==0); // credit exhausted
    prediction.completed(30.1,.4);
    assert(delay()==0); // 4.01 ms credit is still below the 4.13 ms timeout
    prediction.completed(30.1,.4);
    assert(delay()>0);
    prediction.deviation=1.5;
    assert(delay()==0);
    prediction.deviation=0;
    prediction.preparation=2.9;
    assert(delay()==0);
    prediction.preparation=.4;
    prediction.waited(.2,false);
    assert(delay()==0 && prediction.cooldown>0);
    prediction.submitted(30,300,8,true);
    assert(!prediction.stable && !prediction.samples && !prediction.credit);
    hexen::CorrectionCadence two;
    for(int i=1;i<=6;++i) {
        two.submitted(2*i,2*i*16.67,8,true);
        two.work=30;
        two.completed(30,.3);
    }
    assert(two.predicted_wait_ms(13,13*16.67,8,12*16.67+30)==0);
    hexen::CorrectionCadence ground;
    for(int i=1;i<=9;++i) {
        ground.submitted(i,i*16.67,2);
        ground.completed(16.5,1.8);
    }
    const double src=10*16.67;
    const double yield=ground.ground_wait_ms(10,src,2,src+16);
    assert(yield>2 && yield<=3.25);
    assert(!ground.ground_wait_ms(10,src,2,src+12));
    assert(!ground.ground_wait_ms(10,src,2,src+19));
    assert(!ground.ground_wait_ms(10,src,3,src+16));
    assert(!ground.ground_wait_ms(11,src,2,src+16));
    assert(!ground.ground_wait_ms(10,src+2,2,src+18));
    ground.waited(yield,false);
    assert(!ground.ground_wait_ms(10,src,2,src+16));
    // Service at 38 ms on a 72 Hz input cannot sustain 30/s when locked.
    hexen::CorrectionCadence below;
    for(int i=1;i<=6;++i) {
        below.submitted(3*i,3*i*13.89,8,true);
        below.work=38;
        below.completed(38,.3);
    }
    assert(below.predicted_wait_ms(20,20*13.89,8,18*13.89+38)==0);
    hexen::CorrectionCadence slow_graph;
    for (int i=1;i<=5;++i)
        slow_graph.submitted(i*4,i*4*8.33,8,true);
    slow_graph.work=30.1;
    const double t=23*8.33;
    assert(slow_graph.fresh_wait_ms(23,t,8,t+5.4)>3);
    assert(slow_graph.fresh_wait_ms(23,t,8,t+5.4)<=5.5);
    assert(slow_graph.fresh_wait_ms(23,t,8,t+9)==0);
    assert(slow_graph.fresh_wait_ms(23,t,9,t+5)==0);
    assert(slow_graph.fresh_wait_ms(23,t+2,8,t+6)==0);
    assert(slow_graph.fresh_wait_ms(22,t,8,t+6)==0);
    assert(slow_graph.fresh_wait_ms(23,t,8,t)==0);
    slow_graph.work=26;
    assert(slow_graph.fresh_wait_ms(23,t,8,t+5)==0);
    slow_graph.work=30;
    slow_graph.cooldown=2;
    assert(slow_graph.fresh_wait_ms(23,t,8,t+5)==0);
    slow_graph.submitted(29,29*8.33,8,true);
    assert(!slow_graph.stable);
}
""")
            subprocess.run([compiler,"-std=c++17","-static" if os.name=="nt" else "-O2",
                            "-Inative",source,"-o",exe],check=True,timeout=60)
            subprocess.run([exe],check=True,timeout=20)
