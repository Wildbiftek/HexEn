// Weight-free ARM64 compositor checks. See docs/COMPOSITOR.md for build and usage.
#include <cstdio>
#include <random>
#include "universal_teacher_engine.hpp"
#include "overlay_idle.hpp"

using Engine = universal_teacher::UniversalTeacherEngine;
using Clock = std::chrono::steady_clock;

static void check(bool ok, const char *msg) {
    if (!ok)
        throw std::runtime_error(msg);
}

static void check_pool_transitions() {
    for(int n : {1,2,4,8,12}) {
        returnal_fast::ThreadPool pool(n);
        std::atomic<int> hits[12]{};
        for(int i=0;i<12;++i) hits[i]=0;
        std::atomic<int> active{0}, peak{0};
        for(int k=0;k<512;++k) {
            const bool share=(k%5)!=0;
            pool.set_share_cpu(share);
            pool.parallel_for([&](int i,int count) {
                check(count==n && i>=0 && i<count,"bad cooperative band");
                ++hits[i];
                int used=++active;
                int old=peak.load();
                if(share) while(old<used && !peak.compare_exchange_weak(old,used)) {}
                if((i+k)%9==0) std::this_thread::yield();
                --active;
            });
            check(!active.load() && peak.load()<=4,"worker budget");
            if(k%7==0) {
                pool.launch_async_workers([&](int i,int count) {
                    check(count==std::max(n-1,1),"async width");
                    ++hits[i];
                });
                pool.wait_async();
            }
        }
        for(int i=0;i<n;++i)
            check(hits[i]==512+(i<std::max(n-1,1)?74:0),"missing or duplicate pool work");
    }
}

static void check_slots(const char* fixture) {
    for (int mask = 0; mask < 4; ++mask) {
        const Engine::UnifiedIO io{bool(mask & 1), bool(mask & 2)};
        auto e = std::make_unique<Engine>(fixture, true, io);
        const auto& s = e->slot(0);
        check(s.proxy.size() == 8*8*3 && s.edit_grid.size() == s.proxy.size(), "grid allocation");
        check(s.npu_in.size() == (io.registered_input ? 0 : 8*8*32), "input fallback");
        check(s.npu_out.size() == (io.registered_output ? 0 : 8*8*4), "output fallback");
        bool single = false;
        try { (void)e->slot(1); } catch (const std::out_of_range&) { single = true; }
        check(single, "unexpected second unified slot");
    }
    auto legacy = std::make_unique<Engine>(fixture, true);
    check(legacy->slot(1).npu_in.size() == legacy->in_elems() &&
          legacy->slot(1).npu_out.size() == legacy->out_elems() &&
          &legacy->slot(0) != &legacy->slot(1), "missing legacy fallback");
}

static void check_hex_loupe() {
    using overlay_extras::SpeedHex;
    // The upper shoulder extends toward the right, the lower one to the left.
    constexpr auto upper=SpeedHex::row(200,-85,180),lower=SpeedHex::row(200,85,180);
    static_assert(upper.left>90 && upper.right>340 && lower.left<60 && lower.right<310);
    static_assert(SpeedHex::row(200,-28,180).right==380);
    static_assert(SpeedHex::row(200,28,180).left==20);
    constexpr int w=401;
    std::vector<uint32_t> source(w,0xff030506),output(w+2);
    overlay_extras::OverlayPostView view;
    view.split_mode=5;
    view.loupe_half=180;
    // Compare all aperture edges against a full heatmap, including the
    // unaligned scalar tail at the end of this 401-pixel row.
    std::mt19937 rng(894);
    std::vector<uint32_t> input(w),effect(w);
    for(int i=0;i<w;++i) {
        input[i]=0xff000000u|rng();
        effect[i]=0xff000000u|rng();
    }
    auto full=effect;
    view.xray_mode=2;
    view.render_xray_span(2,reinterpret_cast<const uint8_t*>(input.data()),
                          reinterpret_cast<uint8_t*>(full.data()),0,w);
    for(int cx:{0,200,400}) for(int dy=-90;dy<=90;++dy) {
        view.cursor_x=cx;
        view.cursor_y=100;
        auto actual=effect;
        view.apply_row_neon(100+dy,w,reinterpret_cast<const uint8_t*>(input.data()),
                            reinterpret_cast<uint8_t*>(actual.data()),0);
        auto mask=SpeedHex::row(cx,dy,180);
        auto rim=SpeedHex::row(cx,dy,182);
        for(int x=0;x<w;++x) {
            if(mask.contains(x) && std::abs(dy)<85 && x>mask.left && x<mask.right)
                check(actual[x]==full[x],"X-Ray edge rounding changed");
            if(!rim.contains(x)) check(actual[x]==effect[x],"X-Ray escaped its aperture");
        }
    }
    for(int cx:{0,200,400}) for(int xray:{0,1,2}) for(int dy=-90;dy<=90;++dy) {
        view.cursor_x=cx;
        view.cursor_y=100;
        view.xray_mode=xray;
        std::fill(output.begin(),output.end(),0xff607a96);
        view.apply_row_neon(100+dy,w,reinterpret_cast<const uint8_t*>(source.data()),
                            reinterpret_cast<uint8_t*>(output.data()+1),0);
        check(output.front()==0xff607a96 && output.back()==0xff607a96,"Loupe overrun");
        for(int x=0;x<w;++x) {
            const int dx=x-cx;
            if (std::abs(dy)>87 || std::abs(dx)>183 ||
                (dy<-65 && dx<-125) || (dy>65 && dx>125))
                check(output[x+1]==(xray?0xff607a96:source[x]),"Effect leaked beyond sheared edges");
            if (std::abs(dx)<85 && std::abs(dy)<75)
                check((output[x+1]==0xff607a96)==!xray,"Loupe center changed");
        }
    }
}

static void exercise(int w, int h, int gw, int gh, int threads, int runs) {
    auto engine = std::make_unique<Engine>(Engine::CompositorCanvasTag{}, gw, gh);
    engine->configure(w, h);
    returnal_fast::ThreadPool pool(threads);
    const int pitch = w * 4 + (runs ? 0 : 28);
    std::vector<uint8_t> src(size_t(pitch) * h), dst(src.size(), 0xca), ref(dst);
    std::mt19937 rng(4567);
    for (auto &v : src)
        v = uint8_t(rng());
    auto &slot = engine->slot(0);
    for (auto &v : slot.edit_grid)
        v = (int(rng() % 2001) - 1000) / 2000.f;
    for (auto &v : slot.proxy)
        v = (rng() % 1001) / 1000.f;
    for (bool jbu : {false, true}) {
        for (int dx : {0, -5, 7, -gw, gw}) {
            int split = dx == 7 ? w / 2 : 0;
            overlay_extras::OverlayPostView view;
            view.split_mode = 5;
            view.cursor_x = w / 2;
            view.cursor_y = h / 2;
            view.loupe_half = std::min(180, h / 5);
            bool loupe = false;
            auto compose = [&](std::vector<uint8_t> &out) {
                engine->compose_edit(slot.edit_grid, slot.proxy, src.data(), pitch, out.data(), pitch, 255.f,
                                     1.75f, jbu, dx, dx ? -3 : 0, pool, split, loupe ? &view : nullptr);
            };
            if (!runs) {
                engine->set_fast_host_pipeline(false);
                compose(ref);
                engine->set_fast_host_pipeline(true);
                compose(dst);
                check(dst == ref, "fast/legacy mismatch");
                for (int y = 0; y < h; ++y) {
                    for (int x = 0; x < w; ++x)
                        check(dst[y * pitch + x * 4 + 3] == 255, "alpha");
                    for (int i = w * 4; i < pitch; ++i)
                        check(dst[y * pitch + i] == 0xca, "padding");
                }
                // Compare clipped loupe against an independent full-row post pass.
                if (split)
                    continue;
                for (int x : {0, w / 2, w - 1}) {
                    view.cursor_y = x == 0 ? 0 : (x == w - 1 ? h - 1 : h / 2);
                    view.cursor_x = x;
                    auto expected = ref;
                    for (int y = 0; y < h; ++y)
                        view.apply_row_neon(y, w, src.data() + y * pitch, expected.data() + y * pitch, split);
                    loupe = true;
                    std::fill(dst.begin(), dst.end(), 0xca);
                    compose(dst);
                    check(dst == expected, "loupe mismatch");
                }
                continue;
            }
            for (bool clipped : {false, true}) {
                loupe = clipped;
                std::vector<double> ms(runs);
                for (int i = 0; i < 30; ++i)
                    compose(dst);
                ULONG64 start = 0, end = 0;
                check(QueryProcessCycleTime(GetCurrentProcess(), &start), "cycle counter unavailable");
                for (auto &t : ms) {
                    auto t0 = Clock::now();
                    compose(dst);
                    t = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
                }
                check(QueryProcessCycleTime(GetCurrentProcess(), &end), "cycle counter unavailable");
                std::sort(ms.begin(), ms.end());
                printf("%dx%d g%d %dt %s%s p50=%.4f p95=%.4f ms Mcycles/frame=%.3f\n", w, h, gw, threads,
                       jbu ? "JBU" : "Surface", loupe ? "-loupe" : "", ms[runs / 2], ms[runs * 95 / 100],
                       (end - start) * 1e-6 / runs);
            }
            break;
        }
    }
}

// Constant edit, perfectly matched guidance. Sweep the fractional part of
// the signed lighting correction across dark and bright 8-bit input levels.
static void ramp() {
    constexpr int w = 256, h = 16;
    Engine engine(Engine::CompositorCanvasTag{}, w, h);
    engine.configure(w, h);
    returnal_fast::ThreadPool pool(1);
    std::vector<uint8_t> src(w * h * 4), dst(src.size());
    auto &s = engine.slot(0);
    for (int i = 0; i < w * h; ++i) {
        for (int k = 0; k < 3; ++k) {
            src[i * 4 + k] = i % 256;
            s.proxy[3 * i + k] = float(i % 256) / 255.f;
        }
    }
    for (bool jbu : {false, true}) {
        int errors = 0, samples = 0;
        for (int step = -511; step <= 511; step += 2) {
            float delta = step / 128.f;
            std::fill(s.edit_grid.begin(), s.edit_grid.end(), delta / 255.f);
            engine.compose_edit(s.edit_grid, s.proxy, src.data(), 4 * w, dst.data(), 4 * w, 255, 1, jbu, 0, 0,
                                pool);
            for (int x = 0; x < w; ++x) {
                int expected = std::clamp(int(std::round(x + delta)), 0, 255);
                errors += dst[4 * x] != expected;
                ++samples;
            }
        }
        printf("%s ramp mismatches %d/%d\n", jbu ? "JBU" : "Surface", errors, samples);
        check(errors == 0, "grayscale ramp rounding regression");
    }
}

// An independent double-precision reference for a gradient with a hard
// edge, small texture variations, and spatially varying signed edits.
static void scene() {
    constexpr int w = 640, h = 360, gw = 80, gh = 45;
    Engine engine(Engine::CompositorCanvasTag{}, gw, gh);
    engine.configure(w, h);
    returnal_fast::ThreadPool pool(2);
    auto &s = engine.slot(0);
    std::vector<uint8_t> src(w * h * 4, 255), dst(src.size());
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            for (int k = 0; k < 3; ++k) {
                int light = 16 + 70 * y / h + 35 * x / w + 15 * k + (x * 2 > y + 370 ? 72 : 0);
                src[(y * w + x) * 4 + 2 - k] = uint8_t(light + (x * 17 + y * 7 + k) % 13);
            }
    engine.downsample_proxy(src.data(), w * 4, s.proxy, pool);
    for (int y = 0; y < gh; ++y)
        for (int x = 0; x < gw; ++x)
            for (int k = 0; k < 3; ++k)
                s.edit_grid[(y * gw + x) * 3 + k] = float(0.085 * std::sin(x * 0.22 + y * 0.11 + k));
    for (bool jbu : {false, true}) {
        engine.compose_edit(s.edit_grid, s.proxy, src.data(), w * 4, dst.data(), w * 4, 255, 1, jbu, 0, 0,
                            pool);
        int errors = 0, worst = 0;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const double gx = std::clamp((x + 0.5) * gw / w - 0.5, 0., double(gw - 1));
                const double gy = std::clamp((y + 0.5) * gh / h - 0.5, 0., double(gh - 1));
                const int i = (y * w + x) * 4;
                double edit[3] = {}, proxy[3] = {}, sum = 0;
                for (int r = 0; r < 2; ++r)
                    for (int c = 0; c < 2; ++c) {
                        const int j =
                            3 * (std::min(int(gy) + r, gh - 1) * gw + std::min(int(gx) + c, gw - 1));
                        double weight = (1 - std::abs(gx - int(gx) - c)) * (1 - std::abs(gy - int(gy) - r));
                        double d2 = 0;
                        for (int k = 0; k < 3; ++k) {
                            proxy[k] += weight * 255 * s.proxy[j + k];
                            double diff = src[i + 2 - k] / 255. - s.proxy[j + k];
                            d2 += diff * diff;
                        }
                        if (jbu)
                            weight /= 1 + 55 * d2;
                        sum += weight;
                        for (int k = 0; k < 3; ++k)
                            edit[k] += weight * 255 * s.edit_grid[j + k];
                    }
                double d = -16.;
                for (int k = 0; k < 3; ++k)
                    d += std::abs(src[i + 2 - k] - proxy[k]);
                d = std::max(0., d);
                const double conf = jbu ? std::min(1., 3.5 * sum) / (sum + 1e-6) : 1. / (1. + 0.0028 * d * d);
                for (int k = 0; k < 3; ++k) {
                    int expected = std::clamp(int(std::round(src[i + 2 - k] + edit[k] * conf)), 0, 255);
                    int diff = std::abs(expected - dst[i + 2 - k]);
                    errors += (diff > 0);
                    worst = std::max(worst, diff);
                }
            }
        printf("%s scene mismatches %d/%d, max %d\n", jbu ? "JBU" : "Surface", errors, w * h * 3, worst);
        check(worst <= 1 && errors < w * h * 3 * 0.012, "scene exceeds reference error budget");
    }
}

static void idle_timing() {
    using overlay_extras::saved_deadline_hz;
    using overlay_extras::next_deadline_hz;
    check(overlay_extras::default_deadline_hz == 60, "default deadline");
    check(saved_deadline_hz(-1) == 60 && saved_deadline_hz(241) == 60 &&
          saved_deadline_hz(0) == 0 && saved_deadline_hz(15) == 15 &&
          saved_deadline_hz(240) == 240, "deadline preference validation");
    check(next_deadline_hz(60) == 72 && next_deadline_hz(240) == 30 &&
          next_deadline_hz(119) == 120, "deadline rate control");
    using overlay_extras::NpuDeadline;
    NpuDeadline guard;
    bool duty = false;
    auto window = [&](double elapsed, double qnn) {
        for (int i = 0; i < NpuDeadline::window; ++i)
            duty = guard.observe(duty, 16.67, elapsed, qnn);
    };
    window(4, 0);
    check(!duty && !guard.samples, "cache hits cannot qualify");
    window(16.1, 13);
    check(!duty, "too little slack for duty cycling");
    window(15, 12.7);
    check(duty && !guard.blocked, "qualify with measured headroom");
    window(15.1, 12.75);
    check(duty, "steady-state duty cycling");
    check(guard.observe(duty, 16.67, 17, 13), "tolerate one outlier");
    duty = guard.observe(duty, 16.67, 17, 13);
    check(!duty && guard.blocked, "late frames restore burst");
    window(10, 7);
    check(!duty, "no repeated voting after fallback");
    guard = {};
    window(14, 11);
    window(14.3, 11.3);
    check(!duty && guard.blocked, "inference slowdown restores burst");
    guard = {};
    window(14, 11);
    window(14.6, 11);
    check(!duty && guard.blocked, "tail slowdown restores burst");

    overlay_extras::NpuIdleTimer t;
    check(!t.ready(0, false) && !t.ready(499, false), "early idle");
    check(t.ready(500, false), "timeout must relax");
    check(!t.ready(510, true), "busy producer");
    check(!t.ready(900, false) && !t.ready(1399, false), "drain must restart timer");
    check(t.remaining_ms(1399) == 1 && t.ready(1400, false), "idle after drain");
    t.reset();
    check(!t.ready(1500, false), "new inference must restart timer");
}

static void npu_reuse_checks() {
    using overlay_extras::preset_poll_us;
    check(preset_poll_us(1000, true, true, true) == 800, "two-pass short 320 default");
    check(preset_poll_us(1000, true, true, false) == 1000, "single or mixed grid");
    check(preset_poll_us(1000, true, false, true) == 1000, "original graph");
    check(preset_poll_us(0, false, true, true) == 0, "explicit polling off");
    check(preset_poll_us(1000, false, true, true) == 1000, "explicit polling time");
    check(preset_poll_us(1000, true, false, false, true) == 250, "staged single pass");
    check(preset_poll_us(1000, false, false, false, true) == 1000, "staged explicit override");
    check(preset_poll_us(0, false, false, false, true) == 0, "staged interrupt override");

    overlay_extras::LastNpuInput key{2, 42};
    std::vector<float> p(320 * 192 * 3, .25f), q(p);
    check(key.matches(2, 42, p, q), "identical input");
    check(!key.matches(1, 42, p, q), "different preset");
    check(!key.matches(2, 43, p, q), "graph output overwritten");
    q.back() = std::nextafter(q.back(), 1.f);
    check(!key.matches(2, 42, p, q), "one changed bit at end");
    q.pop_back();
    check(!key.matches(2, 42, p, q), "shape mismatch");
    check(!overlay_extras::LastNpuInput{}.matches(0, 0, p, p), "cold cache");

    // Include partial NEON groups, saturated pixels and non-exact FP32 sums.
    constexpr int w = 323, h = 29;
    auto engine = std::make_unique<Engine>(Engine::CompositorCanvasTag{}, w, h);
    returnal_fast::ThreadPool pool(3);
    std::mt19937 rng(438);
    std::vector<uint16_t> raw(w * h * 4);
    p.resize(w * h * 3);
    for (auto& u : raw) u = uint16_t(rng() % 6);
    for (auto& x : p) x = float(rng() % 4097) / 4096.f;
    std::vector<float> delta, fused;
    engine->decode_raw_delta_grid_ptr(p.data(), raw.data(), delta, pool);
    engine->decode_raw_delta_grid_ptr<true>(p.data(), raw.data(), fused, pool);
    for (size_t i = 0; i < p.size(); ++i)
        check(fused[i] == std::clamp(p[i] + delta[i], 0.f, 1.f), "pass-2 bridge rounding");
}

static void history_alignment() {
    constexpr int w = 323, h = 192; // includes scalar tail
    auto e = std::make_unique<Engine>(Engine::CompositorCanvasTag{}, w, h);
    returnal_fast::ThreadPool pool(3);
    std::vector<uint16_t> input(w * h * 4, uint16_t(e->out_zp()));
    std::vector<float> prev(w * h * 3), cur(prev), edit(prev), result(prev), baseline(prev);
    std::mt19937 rng(735);
    for (size_t i = 0; i < prev.size(); ++i) {
        prev[i] = 0.1f + (rng() % 800) * 0.001f;
        edit[i] = 0.01f + (rng() % 80) * 0.001f;
    }
    auto decode = [&](bool enabled, bool use, std::vector<float>& out) {
        e->set_temporal_reprojection(enabled);
        e->debug_decode_pure_u16_neon(input.data(), cur.data(), cur.data(), prev.data(),
                                      edit.data(), out.data(), use, 0.30f, pool);
    };
    for (int dx : {-23, -13, -7, -4, -3, -2, -1, 1, 2, 3, 4, 7, 13, 23}) {
        const int dy = (std::abs(dx) > 8 ? 11 : dx % 2 ? 5 : 2) * (dx > 0 ? -1 : 1);
        std::fill(cur.begin(), cur.end(), 0.f);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                if (x-dx >= 0 && x-dx < w && y-dy >= 0 && y-dy < h)
                    std::copy_n(&prev[((y-dy)*w+x-dx)*3], 3, &cur[(y*w+x)*3]);
        cur[(45*w+65)*3] = 1.f; // occlusion rejects entire RGB history
        decode(true, true, result);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                for (int k = 0; k < 3; ++k) {
                    const bool match = x-dx >= 0 && x-dx < w && y-dy >= 0 && y-dy < h
                        && !(x == 65 && y == 45);
                    const float want = match ? 0.85f * edit[((y-dy)*w+x-dx)*3+k] : 0.f;
                    check(std::fabs(result[(y*w+x)*3+k] - want) < 1e-6f, "shifted history or border");
                }
        decode(true, false, result);
        for (float x : result) check(x == 0.f, "history reset");
    }
    cur = prev;
    decode(false, true, baseline);
    decode(true, true, result);
    check(result == baseline, "stationary history changed");
    for (float& x : cur) x = (rng() % 1000) * 0.001f;
    cur[0] = prev[0]; cur[1] = prev[1]; cur[2] = prev[2];
    decode(true, true, result);
    for (float x : result) check(x == 0.f, "history survived a hard cut");
}

// Deterministic diagnostic. Timing is informational, never a test assertion.
static void motion_benchmark() {
    for (const auto w : {320, 384, 512, 640}) {
        const int h = w == 320 ? 192 : w == 384 ? 224 : w * 9 / 16;
        auto e = std::make_unique<Engine>(Engine::CompositorCanvasTag{}, w, h);
        e->set_fast_host_pipeline(true);
        std::vector<float> prev(w*h*3), cur(prev);
        std::mt19937 rng(621);
        for (float& x : prev) x = float(rng() % 256) / 255.f;
        for (const auto dx : {2, 5, 13, 23, 0}) {
            const int dy = dx ? -(dx/2+1) : 0;
            for (int y=0; y<h; ++y) for (int x=0; x<w; ++x) {
                for (int c=0; c<3; ++c)
                    cur[(y*w+x)*3+c] = dx ? prev[(((y-dy)%h)*w+(x+w-dx)%w)*3+c]
                                           : float(rng()%256)/255.f;
            }
            for (bool history : {false, true}) {
                std::vector<double> us;
                int accepted=0, bx=0, by=0;
                for (int k=-20; k<200; ++k) {
                    int tx=0, ty=0;
                    auto start = Clock::now();
                    bool ok = e->estimate_shift_data(prev.data(),cur.data(),tx,ty,history);
                    auto stop = Clock::now();
                    if (k >= 0) {
                        us.push_back(std::chrono::duration<double,std::micro>(stop-start).count());
                        accepted += int(ok); bx=tx; by=ty;
                    }
                }
                std::sort(us.begin(),us.end());
                printf("%d,%d,%d,%d,%d,%d,%d,%.3f,%.3f\n",w,dx,dy,int(history),accepted,bx,by,us[99],us[189]);
            }
        }
    }
}

static void image_benchmark() {
    constexpr int w=2880,h=1800;
    std::vector<uint8_t> src(w*h*4,128), dst(src.size());
    returnal_fast::ThreadPool pool(8);
    for (auto dims : {std::pair<int,int>{384,224}, {512,288}}) {
        Engine e(Engine::CompositorCanvasTag{},dims.first,dims.second);
        e.configure(w,h);
        auto& s=e.slot(0);
        std::mt19937 rng(935);
        for (auto& v : s.proxy) v=(rng()%256)/255.f;
        for (auto& v : s.edit_grid) v=(int(rng()%201)-100)/1000.f;
        overlay_extras::OverlayPostView tuned;
        tuned.image={115,80,135,65};
        for (bool jbu : {false,true}) {
            std::vector<double> times[2];
            for (int i=-30; i<300; ++i) for (int j=0; j<2; ++j) {
                int mode=(i&1)^j;
                auto start=Clock::now();
                e.compose_edit(s.edit_grid,s.proxy,src.data(),w*4,dst.data(),w*4,255,1,jbu,0,0,pool,0,
                               mode ? &tuned : nullptr);
                if (i>=0) times[mode].push_back(std::chrono::duration<double,std::milli>(Clock::now()-start).count());
            }
            for (auto& run : times) std::sort(run.begin(),run.end());
            printf("grid=%d %s   neutral/tuned ms   p50 %.4f/%.4f   p95 %.4f/%.4f   p95 change %+.4f\n",
                   dims.first,jbu?"JBU":"Surface",times[0][149],times[1][149],
                   times[0][284],times[1][284],times[1][284]-times[0][284]);
        }
    }
}

static void image_controls() {
    // Deliberately odd dimensions exercise both SIMD lanes and scalar tails.
    constexpr int w=81,h=63,pitch=w*4;
    auto e=std::make_unique<Engine>(Engine::CompositorCanvasTag{}, w,h);
    e->configure(w,h);
    returnal_fast::ThreadPool pool(4);
    auto& s=e->slot(0);
    std::vector<uint8_t> src(pitch*h,128), out(src.size());
    overlay_extras::OverlayPostView pv;
    for (int i=3;i<int(src.size());i+=4) src[i]=255;
    for (bool jbu : {false,true}) {
        auto render=[&](const overlay_extras::OverlayPostView* view,int split=0,bool accept=true) {
            e->compose_edit(s.edit_grid,s.proxy,src.data(),pitch,out.data(),pitch,255,1,jbu,0,0,pool,split,view,accept);
            return out;
        };
        std::fill(s.proxy.begin(),s.proxy.end(),128.f/255);
        std::fill(s.edit_grid.begin(),s.edit_grid.end(),.1f);
        pv.image={};
        const auto neutral=render(nullptr);
        check(render(&pv)==neutral && neutral[0]>145,"neutral tuning parity");
        pv.image={0,100,100,0};
        check(render(&pv)==src,"flat edit leaked through lighting control");
        pv.image={100,0,0,0};
        check(render(&pv)==neutral,"color or detail changed flat light");
        for (size_t i=0;i<s.edit_grid.size();i+=3) {
            s.edit_grid[i]=.1f;
            s.edit_grid[i+1]=0;
            s.edit_grid[i+2]=-.1f;
        }
        check(render(&pv)==src,"isoluminant edit leaked through color control");
        pv.image={0,100,0,0};
        check(render(&pv)==render(nullptr),"color control changed chroma");
        for (int i=0;i<w*h;++i)
            std::fill_n(&s.edit_grid[i*3],3,i%2 ? .1f : -.1f);
        pv.image={100,100,0,0};
        auto blur=render(&pv);
        check(blur[4*(w+1)]==128 && blur[4*(w+2)]==128,"detail band mismatch");
        pv.image={0,0,100,0};
        auto sharp=render(&pv);
        check(sharp[4*(w+1)]<110 && sharp[4*(w+2)]>145,"lighting band mismatch");
        auto split=render(&pv,41);
        for (int y=0;y<h;++y) {
            check(std::equal(&src[y*pitch],&src[y*pitch+39*4],&split[y*pitch]),"split source modified");
        }
        check(render(&pv,0,false)==src,"rejected frame received an edit");
        std::fill(s.proxy.begin(),s.proxy.end(),240.f/255);
        for (int i=0;i<w*h;++i) std::fill_n(&src[i*4],3,240);
        pv.image={100,100,100,100};
        auto protected_frame=render(&pv);
        auto raw=render(nullptr);
        check(protected_frame[0]==raw[0] && protected_frame[4]<raw[4] && protected_frame[4]>=240,
              "highlight guard must attenuate only positive correction");
        for (int i=0;i<w*h;++i) std::fill_n(&src[i*4],3,128);
    }
}

static void local_motion_detail() {
    // Odd dimensions exercise the partial strip and the right/bottom guards.
    constexpr int w=113, h=91, stride=3*w;
    returnal_fast::ThreadPool pool(4);
    universal_teacher::LocalMotion field;
    std::vector<float> ref(stride*h), edit(ref.size()), cur;
    std::mt19937 rng(79);
    for (size_t i=0; i<ref.size(); ++i) {
        ref[i]=float(rng()%256)/255.f;
        edit[i]=float(rng()%256)/255.f-.5f;
    }
    const int x=48, y=32;
    cur=ref;
    check(!field.build(ref,edit,cur,w,h,0,0,pool),"identical frame produced residual motion");
    check(!field.build(ref,edit,ref,w,h,0,0,pool),"published frame produced residual motion");
    auto move_tile = [&](int dx, int dy) {
        cur=ref;
        for (int j=y; j<y+16; ++j)
            std::copy_n(&ref[(j+dy)*stride+3*(x+dx)], 48, &cur[j*stride+3*x]);
    };
    for (auto shift : {std::pair<int,int>{1,-1}, {-7,5}, {3,2}, {8,-8}}) {
        const auto [dx,dy]=shift;
        move_tile(dx,dy);
        // One pixel of stationary UI within a moving tile must keep its edit.
        const int hud=(y+8)*stride+3*(x+8);
        std::copy_n(&ref[hud],3,&cur[hud]);
        check(field.build(ref,edit,cur,w,h,0,0,pool) && field.blocks()==1,
              "missed fine-detail translation");
        for (bool proxy : {false,true}) {
            const auto& data=proxy ? ref : edit;
            auto row=field.row(data.data(),y+8,stride,proxy);
            check(std::equal(row+3*(x+8),row+3*(x+9),&data[hud]),"moved stationary UI");
            for (int i=0; i<16; ++i) {
                const int target=hud+3*(i-8), source=target+dy*stride+3*dx;
                if (i==8 || std::abs(ref[target]-ref[source])<.06f) continue;
                for (int k=0; k<3; ++k)
                    check(std::abs(row[3*(x+i)+k]-data[source+k])<1e-6f,"proxy/edit moved apart");
            }
        }
    }
    // A repeating pattern with multiple equally good matches must not drag
    // an unrelated edit from the first matching copy in search order.
    for (int j=0; j<h; ++j) for (int i=8; i<w; ++i)
        std::copy_n(&ref[j*stride+3*(i%8)],3,&ref[j*stride+3*i]);
    move_tile(4,0);
    check(!field.build(ref,edit,cur,w,h,0,0,pool),"ambiguous repeating texture accepted");

    // Sub-pixel (0,0) residual refinement: a smooth texture shifted by +0.35 proxy px
    // should recover a non-zero fractional residual around (0,0) instead of snapping to 0.
    {
        std::vector<float> sref(stride*h), scur(stride*h);
        auto sample_pattern = [](float fx, float fy, int k) {
            return 0.5f + 0.25f * std::sin(fx * 0.65f + float(k) * 1.1f)
                        + 0.20f * std::cos(fy * 0.55f - float(k) * 0.7f);
        };
        for (int j=0; j<h; ++j)
            for (int i=0; i<w; ++i)
                for (int k=0; k<3; ++k) {
                    sref[j*stride + 3*i + k] = sample_pattern(float(i), float(j), k);
                    scur[j*stride + 3*i + k] = sample_pattern(float(i) + 0.35f, float(j) - 0.25f, k);
                }
        float rx = 0.f, ry = 0.f;
        const int off = 32*stride + 48*3;
        const bool ok = universal_teacher::LocalMotion::match_residual(
            sref.data() + off, scur.data() + off, stride, 0, 0, rx, ry);
        check(ok && rx > 0.15f && rx < 0.50f && ry < -0.10f && ry > -0.50f,
              "sub-pixel (0,0) residual refinement failed");
    }

    // 3x3 neighbor consensus: a periodic center tile surrounded by unique moving tiles
    // shifting coherently by (+4, 0) should be rescued while an isolated periodic tile is rejected.
    {
        std::vector<float> cref(stride*h), ccur(stride*h), cedit(stride*h, 0.2f);
        std::mt19937 crng(12345);
        for (size_t i=0; i<cref.size(); ++i) cref[i] = float(crng() % 256) / 255.f;
        // Make tile (3,2) -> x=[48..63], y=[32..47] (plus its +-9 halo) horizontally periodic (period 4)
        for (int j=32; j<48; ++j) {
            for (int i=48-8; i<64+9; ++i) {
                const int src_i = 48 + (((i - 48) % 4 + 4) % 4);
                std::copy_n(&cref[j*stride + 3*src_i], 3, &cref[j*stride + 3*i]);
            }
        }
        ccur = cref;
        // Shift a 3x3 neighborhood of tiles (x=[32..79], y=[16..63]) coherently by (+2, 0).
        // On the period-4 center tile, (+2,0), (-2,0), (+6,0), (-6,0) tie -> Pass 1 ambiguous, Pass 2 rescues!
        for (int j=16; j<64; ++j)
            for (int i=32; i<80; ++i)
                std::copy_n(&cref[j*stride + 3*(i+2)], 3, &ccur[j*stride + 3*i]);
        // Center tile alone is ambiguous in Pass 1:
        float rx=0, ry=0;
        check(!universal_teacher::LocalMotion::match_residual(
            cref.data() + 32*stride + 48*3, ccur.data() + 32*stride + 48*3, stride, 0, 0, rx, ry),
            "center periodic tile should be ambiguous alone");
        // With coherent 3x3 neighbors, Pass 2 rescues it (all 9 tiles matched):
        check(field.build(cref, cedit, ccur, w, h, 0, 0, pool) && field.blocks() >= 9,
              "3x3 neighbor consensus failed to rescue coherent moving tile");
    }
}

static void surface_lock_and_white_point_checks() {
    // 1. LastNpuInput wp_milli invalidation
    {
        overlay_extras::LastNpuInput key{2, 42, 1000};
        std::vector<float> p(64 * 3, 0.4f);
        check(key.matches(2, 42, p, p, 1000), "wp_milli exact match");
        check(!key.matches(2, 42, p, p, 1150), "wp_milli change must miss cache");
    }

    // 2. Surface Lock (Off=0 bit-exact, Balanced=1, Strict=2): odd width exercises NEON + scalar tail!
    {
        constexpr int w = 83, h = 45, pitch = w * 4;
        Engine e(Engine::CompositorCanvasTag{}, w, h);
        e.configure(w, h);
        returnal_fast::ThreadPool pool(4);
        auto& s = e.slot(0);
        std::vector<uint8_t> src(size_t(pitch) * h, 255);
        std::vector<uint8_t> out_null(src.size()), out_off(src.size()), out_bal(src.size()), out_str(src.size());
        std::vector<uint8_t> out_jbu_off(src.size()), out_jbu_bal(src.size()), out_legacy(src.size());

        // Left half: attached surface (src == proxy == 120). Right half: partially detached (src == 120, proxy == 138,
        // L1=54) with strong colorful neural edit (+0.28 R, -0.05 G, -0.22 B) where standard Bilinear leaks ~25 LSB fringe.
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const int pi = y * pitch + x * 4;
                src[pi + 0] = 120; src[pi + 1] = 120; src[pi + 2] = 120; src[pi + 3] = 255;
                const int gi = (y * w + x) * 3;
                const float pv_c = (x < w / 2) ? (120.f / 255.f) : (138.f / 255.f);
                s.proxy[gi + 0] = pv_c; s.proxy[gi + 1] = pv_c; s.proxy[gi + 2] = pv_c;
                s.edit_grid[gi + 0] = 0.28f; s.edit_grid[gi + 1] = -0.05f; s.edit_grid[gi + 2] = -0.22f;
            }
        }
        overlay_extras::OverlayPostView pv_off{}; pv_off.surface_lock = 0;
        overlay_extras::OverlayPostView pv_bal{}; pv_bal.surface_lock = 1;
        overlay_extras::OverlayPostView pv_str{}; pv_str.surface_lock = 2;

        // Neutral surface_lock=0 bit-exact vs nullptr on both Bilinear and JBU
        for (bool jbu : {false, true}) {
            e.compose_edit(s.edit_grid, s.proxy, src.data(), pitch, out_null.data(), pitch, 255.f, 1.f, jbu, 0, 0, pool, 0, nullptr);
            e.compose_edit(s.edit_grid, s.proxy, src.data(), pitch, out_off.data(), pitch, 255.f, 1.f, jbu, 0, 0, pool, 0, &pv_off);
            check(out_null == out_off, "surface_lock=0 not bit-exact with nullptr");
        }

        // Fast Bilinear Balanced vs Off
        e.compose_edit(s.edit_grid, s.proxy, src.data(), pitch, out_off.data(), pitch, 255.f, 1.f, false, 0, 0, pool, 0, &pv_off);
        e.compose_edit(s.edit_grid, s.proxy, src.data(), pitch, out_bal.data(), pitch, 255.f, 1.f, false, 0, 0, pool, 0, &pv_bal);
        e.compose_edit(s.edit_grid, s.proxy, src.data(), pitch, out_str.data(), pitch, 255.f, 1.f, false, 0, 0, pool, 0, &pv_str);
        // Fast vs legacy host pipeline parity on Balanced & Strict
        e.set_fast_host_pipeline(false);
        e.compose_edit(s.edit_grid, s.proxy, src.data(), pitch, out_legacy.data(), pitch, 255.f, 1.f, false, 0, 0, pool, 0, &pv_bal);
        check(out_legacy == out_bal, "Surface Lock Balanced fast/legacy mismatch");
        e.compose_edit(s.edit_grid, s.proxy, src.data(), pitch, out_legacy.data(), pitch, 255.f, 1.f, false, 0, 0, pool, 0, &pv_str);
        check(out_legacy == out_str, "Surface Lock Strict fast/legacy mismatch");
        e.set_fast_host_pipeline(true);

        // Attached interior pixel (x=10, y=20) must preserve exact edit
        const int att_i = 20 * pitch + 10 * 4;
        for (int c = 0; c < 3; ++c) {
            check(std::abs(int(out_bal[att_i + c]) - int(out_off[att_i + c])) <= 1, "Balanced altered attached pixel");
            check(std::abs(int(out_str[att_i + c]) - int(out_off[att_i + c])) <= 1, "Strict altered attached pixel");
        }
        // Detached pixel (both NEON x=60 and scalar tail x=82) must cut chroma fringe > 2.5x!
        for (int dx_px : {60, 82}) {
            const int det_i = 20 * pitch + dx_px * 4;
            const int chroma_off = std::abs(int(out_off[det_i + 2]) - int(out_off[det_i + 0]));
            const int chroma_bal = std::abs(int(out_bal[det_i + 2]) - int(out_bal[det_i + 0]));
            check(chroma_off > 4 && chroma_bal * 5 <= chroma_off * 2,
                  "Balanced Chroma Detachment Lock did not reduce detached fringe >= 2.5x");
        }

        // JBU 4-corner mismatch ghost fix: proxy=180 vs src=120 -> r_best ~= 1/(1 + 3*(60*sqrt(55)/255)^2) ~= 0.098
        // Under surface_lock=0, wsum*3.5 ~= 0.34, wait -> make proxy=155 vs src=120:
        // d = 35/255 = 0.137 -> 3*55*d^2 = 3.11 -> r=0.243 -> wsum*3.5=0.85 -> nearly full ghost under Off!
        for (int y = 0; y < h; ++y) {
            for (int x = w / 2; x < w; ++x) {
                const int gi = (y * w + x) * 3;
                s.proxy[gi + 0] = 155.f / 255.f; s.proxy[gi + 1] = 155.f / 255.f; s.proxy[gi + 2] = 155.f / 255.f;
            }
        }
        e.compose_edit(s.edit_grid, s.proxy, src.data(), pitch, out_jbu_off.data(), pitch, 255.f, 1.f, true, 0, 0, pool, 0, &pv_off);
        e.compose_edit(s.edit_grid, s.proxy, src.data(), pitch, out_jbu_bal.data(), pitch, 255.f, 1.f, true, 0, 0, pool, 0, &pv_bal);
        e.compose_edit(s.edit_grid, s.proxy, src.data(), pitch, out_str.data(), pitch, 255.f, 1.f, true, 0, 0, pool, 0, &pv_str);
        for (int dx_px : {60, 82}) {
            const int det_i = 20 * pitch + dx_px * 4;
            const int err_off = std::abs(int(out_jbu_off[det_i + 2]) - 120) + std::abs(int(out_jbu_off[det_i + 0]) - 120);
            const int err_bal = std::abs(int(out_jbu_bal[det_i + 2]) - 120) + std::abs(int(out_jbu_bal[det_i + 0]) - 120);
            const int err_str = std::abs(int(out_str[det_i + 2]) - 120) + std::abs(int(out_str[det_i + 0]) - 120);
            check(err_off > 40 && err_bal * 3 < err_off && err_str * 8 < err_off,
                  "JBU 4-corner mismatch ghost was not suppressed by Surface Lock");
        }
    }

    // 3. White-point decode parity (NEON vs scalar tail on odd width) + monotonic highlight shoulder + W=1.0 exactness
    {
        constexpr int w = 35, h = 9;
        Engine e(Engine::CompositorCanvasTag{}, w, h);
        returnal_fast::ThreadPool pool(2);
        std::vector<uint16_t> raw(w * h * 4);
        std::vector<float> proxy(w * h * 3), d_wp1(w * h * 3), d_wp125(w * h * 3), d_wp080(w * h * 3);
        for (int i = 0; i < w * h; ++i) {
            const float v = float(i) / float(w * h - 1);
            proxy[i * 3 + 0] = v;
            proxy[i * 3 + 1] = std::min(1.f, v * 0.9f);
            proxy[i * 3 + 2] = std::min(1.f, v * 0.8f);
            // Positive head delta on all channels
            raw[i * 4 + 0] = uint16_t(e.out_zp() + 4);
            raw[i * 4 + 1] = uint16_t(e.out_zp() + 4);
            raw[i * 4 + 2] = uint16_t(e.out_zp() + 4);
            raw[i * 4 + 3] = uint16_t(e.out_zp());
        }
        e.set_white_point_scale(1.0f);
        check(!e.has_custom_white_point() && e.white_point_milli() == 1000, "default white point");
        e.decode_raw_delta_grid_ptr(proxy.data(), raw.data(), d_wp1, pool);
        e.set_white_point_scale(1.25f);
        check(e.has_custom_white_point() && e.white_point_milli() == 1250, "custom white point 1.25");
        e.decode_raw_delta_grid_ptr(proxy.data(), raw.data(), d_wp125, pool);
        e.set_white_point_scale(0.80f);
        e.decode_raw_delta_grid_ptr(proxy.data(), raw.data(), d_wp080, pool);
        // Check bounded [0,1] outputs and monotonic shoulder above 0.85
        for (int i = 0; i < w * h; ++i) {
            for (int c = 0; c < 3; ++c) {
                const float p = proxy[i * 3 + c];
                const float out125 = p + d_wp125[i * 3 + c];
                const float out080 = p + d_wp080[i * 3 + c];
                check(out125 >= 0.f && out125 <= 1.0001f && out080 >= 0.f && out080 <= 1.0001f,
                      "white-point decoded output out of [0,1]");
                if (p >= 0.86f && d_wp1[i * 3 + c] > 0.f) {
                    check(d_wp125[i * 3 + c] >= 0.f && out125 <= 1.0f,
                          "white-point highlight shoulder violated sign or ceiling");
                }
            }
        }
        e.set_white_point_scale(1.0f);
        e.set_nr_conditioning(0.5f, 2.0f, 0.1f); // verify clamping
        check(e.has_custom_conditioning(), "custom conditioning active");
        e.set_nr_conditioning(0.0f, 1.0f, 1.0f);
        check(!e.has_custom_conditioning(), "neutral conditioning inactive");
        // Verify positive highlight roll-off: at p >= 0.90, wp=1.25 must not push brighter than wp=1.0
        for (int i = 0; i < w * h; ++i) {
            const float p = proxy[i * 3 + 0];
            if (p >= 0.90f && d_wp1[i * 3 + 0] > 0.001f) {
                check(d_wp125[i * 3 + 0] <= d_wp1[i * 3 + 0] + 1e-4f,
                      "white-point > 1.0 positive lift roll-off failed on highlights");
            }
        }
        // Verify white_point_edit_rgb3_f32<HiWp> matches white_point_edit_scalar within 1e-5 across
        // dark, mid, bright, above-knee (>0.75 / >0.85), >1.0 HDR, and negative scRGB inputs.
#if defined(__ARM_NEON) || defined(__aarch64__)
        {
            const float samples_pa[12] = {-0.25f, 0.02f, 0.18f, 0.45f, 0.72f, 0.79f, 0.88f, 0.95f, 1.15f, 0.30f, 0.76f, -0.05f};
            const float samples_pb[12] = {-0.20f, 0.05f, 0.22f, 0.42f, 0.74f, 0.77f, 0.86f, 0.93f, 1.10f, 0.28f, 0.75f,  0.00f};
            const float samples_h[12]  = { 0.12f, -0.08f, 0.15f, -0.18f, 0.08f, 0.12f, 0.20f, -0.25f, 0.15f, -0.35f, 0.30f, 0.10f};
            for (float test_wp : {1.25f, 0.80f}) {
                const bool hi = test_wp > 1.001f;
                const float inv_w = 1.0f / test_wp;
                const float32x4_t v_w = vdupq_n_f32(test_wp), v_iw = vdupq_n_f32(inv_w);
                for (int base = 0; base < 12; base += 4) {
                    float32x4x3_t pa, pb;
                    for (int ch = 0; ch < 3; ++ch) {
                        float a4[4], b4[4];
                        for (int k = 0; k < 4; ++k) {
                            a4[k] = samples_pa[(base + k + ch * 3) % 12];
                            b4[k] = samples_pb[(base + k + ch * 3) % 12];
                        }
                        pa.val[ch] = vld1q_f32(a4);
                        pb.val[ch] = vld1q_f32(b4);
                    }
                    float h_arr[3][4];
                    for (int ch = 0; ch < 3; ++ch)
                        for (int k = 0; k < 4; ++k)
                            h_arr[ch][k] = samples_h[(base + k + ch * 5) % 12];
                    const float32x4_t vh0 = vld1q_f32(h_arr[0]);
                    const float32x4_t vh1 = vld1q_f32(h_arr[1]);
                    const float32x4_t vh2 = vld1q_f32(h_arr[2]);
                    float32x4_t er, eg, eb;
                    if (hi) Engine::white_point_edit_rgb3_f32<true>(pa, pb, vh0, vh1, vh2, v_w, v_iw, er, eg, eb);
                    else Engine::white_point_edit_rgb3_f32<false>(pa, pb, vh0, vh1, vh2, v_w, v_iw, er, eg, eb);
                    float out[3][4];
                    vst1q_f32(out[0], er); vst1q_f32(out[1], eg); vst1q_f32(out[2], eb);
                    for (int ch = 0; ch < 3; ++ch) {
                        for (int k = 0; k < 4; ++k) {
                            const int idx = (base + k + ch * 3) % 12;
                            const float ref = Engine::white_point_edit_scalar(
                                samples_pa[idx], samples_pb[idx], h_arr[ch][k], test_wp, inv_w);
                            check(std::fabs(out[ch][k] - ref) < 1e-5f,
                                  "white_point_edit_rgb3_f32 diverged from white_point_edit_scalar");
                        }
                    }
                }
            }
        }
#endif
        // Also verify decode_raw_delta_grid_ptr & decode_total_edit_into NEON vs scalar tail on w=15 (0..6 == 8..14)
        {
            constexpr int pw = 15, ph = 1;
            Engine pe(Engine::CompositorCanvasTag{}, pw, ph);
            std::vector<uint16_t> praw(pw * 4);
            std::vector<float> pxy(pw * 3), pdelta(pw * 3), pedit(pw * 3);
            for (int c = 0; c < pw; ++c) {
                const int m = (c >= 8) ? (c - 8) : c;
                const float v = (m == 6) ? 0.94f : float(m) * 0.14f;
                pxy[c * 3 + 0] = v;
                pxy[c * 3 + 1] = std::min(1.0f, v * 0.85f);
                pxy[c * 3 + 2] = std::min(1.0f, v * 0.70f);
                praw[c * 4 + 0] = uint16_t(pe.out_zp() + (m % 4) + 1);
                praw[c * 4 + 1] = uint16_t(pe.out_zp() + ((m + 1) % 4) + 1);
                praw[c * 4 + 2] = uint16_t(pe.out_zp() + ((m + 2) % 4) + 1);
                praw[c * 4 + 3] = uint16_t(pe.out_zp());
            }
            for (float wp_v : {0.80f, 1.00f, 1.25f}) {
                pe.set_white_point_scale(wp_v);
                pe.decode_raw_delta_grid_ptr(pxy.data(), praw.data(), pdelta, pool);
                pe.decode_total_edit_into(pxy.data(), pxy, praw.data(), 0.0f, pedit, pool, true, nullptr);
                for (int c = 0; c < 7; ++c) {
                    for (int ch = 0; ch < 3; ++ch) {
                        check(std::fabs(pdelta[c * 3 + ch] - pdelta[(c + 8) * 3 + ch]) < 1e-5f,
                              "decode_raw_delta_grid_ptr NEON vs scalar tail mismatch");
                        check(std::fabs(pedit[c * 3 + ch] - pedit[(c + 8) * 3 + ch]) < 1e-5f,
                              "decode_total_edit_into NEON vs scalar tail mismatch");
                    }
                }
            }
        }
    }

    // 4. Single-pass global sub-cell alignment (sub_dx, sub_dy) + compose_edit fast/legacy parity
    {
        constexpr int w = 384, h = 256, gw = 96, gh = 64, pitch = w * 4;
        Engine e(Engine::CompositorCanvasTag{}, gw, gh);
        e.configure(w, h);
        e.set_temporal_reprojection(true);
        returnal_fast::ThreadPool pool(4);
        auto& s = e.slot(0);
        auto pat = [](float fx, float fy, int c) {
            return std::clamp(0.5f + 0.18f * std::sin(fx * 0.45f + float(c)) + 0.15f * std::cos(fy * 0.35f - float(c)), 0.f, 1.f);
        };
        std::vector<float> cur_proxy(gw * gh * 3);
        std::vector<uint8_t> src(size_t(pitch) * h, 255), out_fast(src.size()), out_leg(src.size()), out_zero(src.size());
        for (int y = 0; y < gh; ++y)
            for (int x = 0; x < gw; ++x)
                for (int c = 0; c < 3; ++c) {
                    s.proxy[(y * gw + x) * 3 + c] = pat(float(x), float(y), c);
                    cur_proxy[(y * gw + x) * 3 + c] = pat(float(x) - 0.35f, float(y) + 0.25f, c);
                    s.edit_grid[(y * gw + x) * 3 + c] = 0.15f * std::sin(float(x) * 0.55f + float(c));
                }
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                for (int c = 0; c < 3; ++c)
                    src[y * pitch + x * 4 + (2 - c)] = uint8_t(std::lround(pat(float(x) / 4.f - 0.35f, float(y) / 4.f + 0.25f, c) * 255.f));
        int dx = 99, dy = 99;
        float sub_dx = 0.f, sub_dy = 0.f;
        e.align_display(s.proxy, cur_proxy, dx, dy, false, pan::Mode::Off, nullptr, nullptr, &sub_dx, &sub_dy);
        check(dx == 0 && dy == 0 && sub_dx > 0.15f && sub_dx < 0.49f && sub_dy < -0.10f && sub_dy > -0.49f,
              "align_display parabolic sub-cell shift failed");
        overlay_extras::OverlayPostView pv{}; pv.surface_lock = 1;
        e.compose_edit(s.edit_grid, s.proxy, src.data(), pitch, out_fast.data(), pitch, 255.f, 1.f, false, dx, dy, pool, 0, &pv, true, nullptr, sub_dx, sub_dy);
        e.set_fast_host_pipeline(false);
        e.compose_edit(s.edit_grid, s.proxy, src.data(), pitch, out_leg.data(), pitch, 255.f, 1.f, false, dx, dy, pool, 0, &pv, true, nullptr, sub_dx, sub_dy);
        e.set_fast_host_pipeline(true);
        check(out_fast == out_leg, "sub-cell compose_edit fast/legacy parity failed");
        e.compose_edit(s.edit_grid, s.proxy, src.data(), pitch, out_zero.data(), pitch, 255.f, 1.f, false, 0, 0, pool, 0, &pv, true, nullptr, 0.f, 0.f);
        check(out_fast != out_zero, "sub-cell shift had no effect");
    }
}

static void check_balanced_compose() {
    // Odd height and padded pitches exercise strip boundaries and row tails.
    constexpr int w=641, h=397;
    Engine e(Engine::CompositorCanvasTag{}, 96, 64);
    e.configure(w,h);
    auto& s=e.slot(0);
    std::mt19937 rng(94);
    for (auto& v:s.proxy) v=(rng()%256)/255.f;
    for (auto& v:s.edit_grid) v=(int(rng()%201)-100)/1000.f;
    returnal_fast::ThreadPool pool(8);
    pool.set_share_cpu(true);
    overlay_extras::OverlayPostView view{};
    view.surface_lock=1;
    for (bool hdr:{false,true}) {
        const int pitch=(w+3)*(hdr ? 8 : 4);
        std::vector<uint8_t> src(size_t(h)*pitch);
        for (auto& v:src) v=uint8_t(rng());
        if (hdr) for (size_t i=1;i<src.size();i+=2) src[i]=0x30+(src[i]%16);
        for (bool jbu:{false,true}) {
            auto render=[&](bool balanced) {
                pool.set_balance_compose(balanced);
                std::vector<uint8_t> dst(src.size(),0xa5);
                if (hdr) e.compose_edit_rgba16f(s.edit_grid,s.proxy,src.data(),pitch,dst.data(),pitch,
                                              255.f,1.f,jbu,1,-1,{},pool,73,&view);
                else e.compose_edit(s.edit_grid,s.proxy,src.data(),pitch,dst.data(),pitch,
                                    255.f,1.f,jbu,1,-1,pool,73,&view);
                return dst;
            };
            const auto expected=render(false);
            for (int repeat=0;repeat<3;++repeat)
                check(render(true)==expected,"balanced composition changed pixel data");
        }
    }
}

static void surface_lock_benchmark() {
    constexpr int w = 2880, h = 1800, gw = 384, gh = 224;
    Engine e(Engine::CompositorCanvasTag{}, gw, gh);
    e.configure(w, h);
    auto& s = e.slot(0);
    std::mt19937 rng(2026);
    std::vector<uint8_t> src(size_t(w) * h * 4), dst(src.size());
    for (auto& v : src) v = uint8_t(rng());
    for (auto& v : s.proxy) v = (rng() % 256) / 255.f;
    for (auto& v : s.edit_grid) v = (int(rng() % 201) - 100) / 1000.f;
    for (bool share : {true, false}) {
        returnal_fast::ThreadPool pool(8);
        pool.set_share_cpu(share);
        for (int sl : {0, 1, 2}) {
            overlay_extras::OverlayPostView pv{};
            pv.surface_lock = sl;
            const auto* ptr = (sl > 0) ? &pv : nullptr;
            std::vector<double> ms;
            for (int i = -20; i < 160; ++i) {
                auto t0 = Clock::now();
                e.compose_edit(s.edit_grid, s.proxy, src.data(), w * 4, dst.data(), w * 4,
                               255.f, 1.35f, false, 0, 0, pool, 0, ptr);
                if (i >= 0) ms.push_back(std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
            }
            std::sort(ms.begin(), ms.end());
            printf("share_cpu=%d surface_lock=%d p50=%.4f p95=%.4f ms\n",
                   int(share), sl, ms[ms.size() / 2], ms[ms.size() * 95 / 100]);
        }
    }
}

static void local_motion_check(bool timing) {
    local_motion_detail();
    returnal_fast::ThreadPool pool(8);
    universal_teacher::LocalMotion field;
    for (auto dims : {std::pair<int,int>{384,224}, {512,288}, {640,360}}) {
        const int w=dims.first, h=dims.second, pitch=w*3;
        std::vector<float> ref(size_t(w)*h*3), cur(ref.size()), edit(ref.size());
        std::mt19937 rng(6654);
        for (size_t i=0;i<ref.size();++i) {
            ref[i]=float(rng()%256)/255.f;
            edit[i]=ref[i]-.5f;
        }
        const int gx=3, gy=-2;
        for (int extent : {0,1,2}) {
            for (int y=0;y<h;++y) for (int x=0;x<w;++x) {
                const bool moving=extent==2 || (extent==1 && x>=w/4 && x<3*w/4 && y>=h/4 && y<3*h/4);
                const int rx=std::clamp(x-gx+(moving?4:0),0,w-1);
                const int ry=std::clamp(y-gy+(moving?-4:0),0,h-1);
                std::copy_n(&ref[ry*pitch+rx*3],3,&cur[y*pitch+x*3]);
            }
            std::vector<double> times;
            for (int run=timing?-30:0; run<(timing?400:1); ++run) {
                const auto start=Clock::now();
                bool valid=field.build(ref,edit,cur,w,h,gx,gy,pool);
                const auto end=Clock::now();
                check(valid==(extent!=0),"wrong local motion decision");
                if (run>=0) times.push_back(std::chrono::duration<double,std::micro>(end-start).count());
            }
            if (extent) {
                const int x=w/2, y=h/2;
                check(std::abs(field.row(edit.data(),y,pitch,false)[3*x]-edit[(y-4)*pitch+3*(x+4)])<0.001f,
                      "incorrect local translation");
                check(field.row(ref.data(),0,pitch,true)==ref.data(),"border should retain global warp");
            }
            if (timing) {
                std::sort(times.begin(),times.end());
                printf("grid=%d extent=%d matched=%d median_us=%.2f p95_us=%.2f\n",
                       w,extent,field.blocks(),times[199],times[379]);
            }
        }
        cur=ref;
        check(!field.build(ref,edit,cur,w,h,0,0,pool),"stale motion on static frame");
        std::fill(cur.begin(),cur.end(),0.99f);
        check(!field.build(ref,edit,cur,w,h,0,0,pool),"accepted unrelated uniform surface");
    }
}

int main(int argc, char **argv) {

    try {
        if (argc == 3 && std::string(argv[1]) == "--slots") {
            check_slots(argv[2]);
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--motion") {
            motion_benchmark();
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--local-motion") {
            local_motion_check(true);
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--surface-lock-bench") {
            surface_lock_benchmark();
            return 0;
        }
        check_pool_transitions();
        check_balanced_compose();
        check_hex_loupe();
        image_controls();
        surface_lock_and_white_point_checks();
        if (argc==2 && std::string(argv[1])=="--image") {
            image_benchmark();
            return 0;
        }
        local_motion_check(false);
        history_alignment();
        idle_timing();
        npu_reuse_checks();
        ramp();
        scene();
        exercise(357, 201, 64, 48, 4, 0);
        exercise(640, 360, 80, 45, 8, 0);
        exercise(201, 357, 48, 64, 4, 0);
        exercise(157, 131, 96, 64, 1, 0);
        exercise(47, 27, 80, 48, 3, 0);
        exercise(3, 17, 16, 16, 2, 0);
        if (argc > 1) {
            int runs = std::max(1, atoi(argv[1])), threads = argc > 2 ? std::max(1, atoi(argv[2])) : 8;
            exercise(2880, 1800, 384, 224, threads, runs);
            exercise(1920, 1080, 640, 360, threads, runs);
        }
    } catch (const std::exception &e) {
        fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
