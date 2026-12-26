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
                        double d2 = 0, pmax = 0;
                        for (int k = 0; k < 3; ++k) {
                            proxy[k] += weight * 255 * s.proxy[j + k];
                            const double spv = src[i + 2 - k] / 255.;
                            const double gpv = s.proxy[j + k];
                            pmax = std::max(pmax, std::max(spv, gpv));
                            double diff = spv - gpv;
                            d2 += diff * diff;
                        }
                        if (jbu) {
                            const double lden = 1.0 + 0.9 * std::max(0.0, pmax - 0.25);
                            const double lden2 = lden * lden;
                            weight *= lden2 / (lden2 + 55.0 * d2);
                        }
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
    check(preset_poll_us(1000, true, false, false, false, true) == 250, "v73 default 250us poll");
    check(preset_poll_us(1000, false, false, false, false, true) == 1000, "v73 explicit override");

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
        e.set_legacy_bright(false);
        e.set_white_point_active(false);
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
        e.set_legacy_bright(false);
        e.set_white_point_active(false);
        e.set_white_point_scale(1.0f);
        e.set_nr_conditioning(0.5f, 2.0f, 0.1f); // verify clamping
        check(e.has_custom_conditioning(), "custom conditioning active");
        e.set_nr_conditioning(0.0f, 1.0f, 1.0f);
        check(!e.has_custom_conditioning(), "neutral conditioning inactive");
        // Verify positive highlight roll-off: at p >= 0.90, wp=1.25 must stay bounded <= 1.0
        for (int i = 0; i < w * h; ++i) {
            const float p = proxy[i * 3 + 0];
            if (p >= 0.90f && d_wp125[i * 3 + 0] > 0.0f) {
                check(p + d_wp125[i * 3 + 0] <= 1.0f + 1e-4f,
                      "white-point > 1.0 positive lift exceeded 1.0 ceiling on highlights");
            }
        }
        // Verify unified white_point_edit_rgb3_f32 & legacy_rgb3_f32 match scalar within 1e-5 across
        // dark, mid, bright, above-knee (>0.80), >1.0 HDR, negative scRGB, W in [0.75, 1.35], and Boost in [1.0, 1.75].
#if defined(__ARM_NEON) || defined(__aarch64__)
        {
            const float samples_pa[12] = {-0.25f, 0.02f, 0.18f, 0.45f, 0.72f, 0.79f, 0.88f, 0.95f, 1.15f, 0.30f, 0.76f, -0.05f};
            const float samples_pb[12] = {-0.20f, 0.05f, 0.22f, 0.42f, 0.74f, 0.77f, 0.86f, 0.93f, 1.10f, 0.28f, 0.75f,  0.00f};
            const float samples_h[12]  = { 0.12f, -0.08f, 0.15f, -0.18f, 0.08f, 0.12f, 0.20f, -0.25f, 0.15f, -0.35f, 0.30f, 0.10f};
            for (float test_wp : {0.75f, 0.80f, 1.00f, 1.002f, 1.25f, 1.35f}) {
                const float inv_w = 1.0f / test_wp;
                const float32x4_t v_w = vdupq_n_f32(test_wp), v_iw = vdupq_n_f32(inv_w);
                const float32x4_t v_knee = vdupq_n_f32(0.80f);
                for (float test_g : {1.00f, 1.35f, 1.75f}) {
                    const float32x4_t v_g = vdupq_n_f32(test_g), v_ig = vdupq_n_f32(1.0f / test_g);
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
                        Engine::white_point_edit_rgb3_f32(pa, pb, vh0, vh1, vh2, v_w, v_iw, v_g, v_ig, v_knee, er, eg, eb);
                        float out[3][4];
                        vst1q_f32(out[0], er); vst1q_f32(out[1], eg); vst1q_f32(out[2], eb);
                        for (int ch = 0; ch < 3; ++ch) {
                            for (int k = 0; k < 4; ++k) {
                                const int idx = (base + k + ch * 3) % 12;
                                const float ref = Engine::white_point_edit_scalar(
                                    samples_pa[idx], samples_pb[idx], h_arr[ch][k], test_wp, inv_w, test_g, 0.80f);
                                check(std::fabs(out[ch][k] - ref) < 1e-5f,
                                      "white_point_edit_rgb3_f32 diverged from white_point_edit_scalar");
                            }
                        }
                    }
                }
                // Also verify legacy --legacy-bright NEON vs scalar parity
                const bool hi = test_wp > 1.001f;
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
                    float32x4_t er, eg, eb;
                    if (hi) Engine::white_point_edit_legacy_rgb3_f32<true>(pa, pb, vld1q_f32(h_arr[0]), vld1q_f32(h_arr[1]), vld1q_f32(h_arr[2]), v_w, v_iw, er, eg, eb);
                    else Engine::white_point_edit_legacy_rgb3_f32<false>(pa, pb, vld1q_f32(h_arr[0]), vld1q_f32(h_arr[1]), vld1q_f32(h_arr[2]), v_w, v_iw, er, eg, eb);
                    float out[3][4];
                    vst1q_f32(out[0], er); vst1q_f32(out[1], eg); vst1q_f32(out[2], eb);
                    for (int ch = 0; ch < 3; ++ch) {
                        for (int k = 0; k < 4; ++k) {
                            const int idx = (base + k + ch * 3) % 12;
                            const float ref = Engine::white_point_edit_legacy_scalar(
                                samples_pa[idx], samples_pb[idx], h_arr[ch][k], test_wp, inv_w);
                            check(std::fabs(out[ch][k] - ref) < 1e-5f,
                                  "white_point_edit_legacy_rgb3_f32 diverged from legacy scalar");
                        }
                    }
                }
            }
        }
#endif
        // Step 2 pass gate: W from 0.75 to 1.35 in steps of 0.001 never moves a result by > 1 level (1/255) per step,
        // and boosted output b + g*edit never exceeds 1.0 (255) for Boost up to 1.75 (both 1-pass and 2-pass).
        {
            const float ps[] = {0.0f, 0.10f, 0.25f, 0.375f, 0.50f, 0.625f, 0.75f, 0.80f, 0.875f, 0.94f, 0.99f};
            const float hs[] = {-0.30f, -0.10f, 0.0f, 0.10f, 0.25f, 0.45f};
            for (float g : {1.00f, 1.35f, 1.75f}) {
                for (float p0 : ps) {
                    for (float h : hs) {
                        float prev_out = 0.0f;
                        for (int wi = 750; wi <= 1350; ++wi) {
                            const float wp = float(wi) * 0.001f;
                            const float ed = Engine::white_point_edit_scalar(p0, p0, h, wp, 1.0f / wp, g, 0.80f);
                            const float out_val = p0 + g * ed;
                            check(out_val <= 1.0f + 1e-5f, "Step 2 unified WP exceeded 1.0 at Boost <= 1.75 (1-pass)");
                            if (wi > 750) {
                                check(std::fabs(out_val - prev_out) * 255.0f <= 1.0f,
                                      "Step 2 unified WP moved > 1 level in 0.001 W step");
                            }
                            prev_out = out_val;
                            // 2-pass check (pass1 uses g=1.0, pass2 uses g)
                            const float e1 = Engine::white_point_edit_scalar(p0, p0, h, wp, 1.0f / wp, 1.0f, 0.80f);
                            const float p1 = std::clamp(p0 + e1, 0.0f, 1.0f);
                            const float e2 = Engine::white_point_edit_scalar(p1, p0, h, wp, 1.0f / wp, g, 0.80f);
                            check(p0 + g * e2 <= 1.0f + 1e-5f, "Step 2 unified WP exceeded 1.0 at Boost <= 1.75 (2-pass)");
                        }
                    }
                }
            }
        }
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

static void anti_flicker_and_area_proxy_checks() {
    // 1. 4x4 stratified area proxy removes fine checkerboard aliasing on BGRA8 and RGBA16F
    {
        constexpr int sw = 320, sh = 192, gw = 40, gh = 24;
        Engine e(Engine::CompositorCanvasTag{}, gw, gh);
        e.configure(sw, sh);
        returnal_fast::ThreadPool pool(4);
        std::vector<uint8_t> bgra(size_t(sw) * sh * 4, 255);
        std::vector<__fp16> f16(size_t(sw) * sh * 4, (__fp16)1.0f);
        // High-frequency 2x2 stripe pattern aligned so 4-pt hits only bright pixels while cell average is 0.5
        for (int y = 0; y < sh; ++y) {
            for (int x = 0; x < sw; ++x) {
                const bool bright = ((x & 3) == 1 || (x & 3) == 2) && ((y & 3) == 1 || (y & 3) == 2);
                const uint8_t v = bright ? 240 : 16;
                const size_t i = (size_t(y) * sw + x) * 4;
                bgra[i + 0] = v; bgra[i + 1] = v; bgra[i + 2] = v; bgra[i + 3] = 255;
                const float lin = bright ? 1.0f : 0.02f;
                f16[i + 0] = (__fp16)lin; f16[i + 1] = (__fp16)lin; f16[i + 2] = (__fp16)lin; f16[i + 3] = (__fp16)1.0f;
            }
        }
        std::vector<float> p4, p16, hf4, hf16;
        e.set_area_proxy(false);
        e.downsample_proxy(bgra.data(), sw * 4, p4, pool);
        e.downsample_proxy_rgba16f(reinterpret_cast<const uint8_t*>(f16.data()), sw * 8, hf4, 1.0f, pool);
        e.set_area_proxy(true);
        e.downsample_proxy(bgra.data(), sw * 4, p16, pool);
        e.downsample_proxy_rgba16f(reinterpret_cast<const uint8_t*>(f16.data()), sw * 8, hf16, 1.0f, pool);
        // True cell mean of the 2x2-out-of-4x4 pattern is 0.25*240 + 0.75*16 = 72/255 = 0.282
        double err4 = 0.0, err16 = 0.0;
        for (size_t i = 0; i < p4.size(); ++i) {
            err4 += std::fabs(p4[i] - (72.0f / 255.0f));
            err16 += std::fabs(p16[i] - (72.0f / 255.0f));
        }
        check(err16 < err4 * 0.25, "area_proxy BGRA8 did not suppress checkerboard aliasing");
        check(hf16.size() == hf4.size() && hf16[0] > 0.1f && hf16[0] < 0.9f, "area_proxy RGBA16F out of range");
        e.set_area_proxy(false);
    }

    // 2. Anti-flicker temporal stabilizer: damps global U8 exposure jump + sub-pixel TAA noise, zero lag on cut!
    {
        constexpr int w = 64, h = 48;
        Engine e(Engine::CompositorCanvasTag{}, w, h);
        returnal_fast::ThreadPool pool(4);
        std::vector<float> prev_p(size_t(w) * h * 3), cur_p(prev_p.size());
        std::vector<float> prev_e(prev_p.size(), 0.04f), raw_e(prev_p.size(), 0.04f + 0.010f);
        std::mt19937 rng(2026);
        for (size_t i = 0; i < prev_p.size(); ++i) {
            prev_p[i] = 0.20f + float(rng() % 500) * 0.001f;
            // Small ~1.5-LSB TAA jitter
            const float j = (float(int(rng() % 301) - 150) * 0.00004f);
            cur_p[i] = std::clamp(prev_p[i] + j, 0.0f, 1.0f);
        }
        std::vector<float> out_e = raw_e;
        std::vector<__fp16> out_fp16(size_t(w) * h * 4, (__fp16)0.0f);
        e.debug_apply_anti_flicker_temporal(cur_p.data(), prev_p.data(), prev_e.data(),
                                            out_e.data(), 0.0f, 0.0f, 0.30f, pool, out_fp16.data());
        double mean_out = 0.0;
        for (float v : out_e) mean_out += v;
        mean_out /= double(out_e.size());
        // Input jumped +0.010 across whole frame on near-identical source; DC+EMA should damp > 80% of the jump!
        check(std::fabs(mean_out - 0.04f) < 0.0020, "anti_flicker_temporal did not damp whole-frame DC jump");
        check(std::fabs(float(out_fp16[0]) - out_e[0]) < 1e-3f, "anti_flicker_temporal FP16 mirror mismatch");

        // Sub-pixel shift (dx=2.5, dy=-1.5) preserves warped interior edit cleanly
        std::vector<float> sh_p(prev_p.size(), 0.5f), sh_e(prev_e.size(), 0.0f);
        for (int y = 4; y < h - 4; ++y)
            for (int x = 4; x < w - 4; ++x)
                for (int c = 0; c < 3; ++c) {
                    const float a = 0.5f * (prev_p[((y + 1) * w + (x - 3)) * 3 + c] + prev_p[((y + 1) * w + (x - 2)) * 3 + c]);
                    const float b = 0.5f * (prev_p[((y + 2) * w + (x - 3)) * 3 + c] + prev_p[((y + 2) * w + (x - 2)) * 3 + c]);
                    sh_p[(y * w + x) * 3 + c] = 0.5f * (a + b);
                }
        e.debug_apply_anti_flicker_temporal(sh_p.data(), prev_p.data(), prev_e.data(),
                                            sh_e.data(), 2.5f, -1.5f, 0.30f, pool);
        check(sh_e[(24 * w + 32) * 3] > 0.025f, "anti_flicker_temporal sub-pixel bilinear warp failed");
    }

    // 3. estimate_shift_data applies real parallax shift even when 0.06 <= best < 0.16
    {
        constexpr int w = 240, h = 144;
        Engine e(Engine::CompositorCanvasTag{}, w, h);
        std::vector<float> a(size_t(w) * h * 3), b(a.size(), 0.2f);
        std::mt19937 rng(99);
        // Non-periodic multi-scale landscape with strong 1D projections (vertical & horizontal structures)
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const float vx = (((x / 12) * 37 + 11) % 23) / 22.0f;
                const float vy = (((y / 10) * 29 + 7) % 19) / 18.0f;
                const float det = float((x * 17 + y * 31) % 13) / 12.0f;
                a[(y * w + x) * 3 + 0] = std::clamp(0.10f + 0.45f * vx + 0.30f * vy + 0.10f * det, 0.f, 1.f);
                a[(y * w + x) * 3 + 1] = std::clamp(0.15f + 0.35f * vx + 0.40f * (1.f - vy), 0.f, 1.f);
                a[(y * w + x) * 3 + 2] = std::clamp(0.20f + 0.50f * (1.f - vx) + 0.20f * det, 0.f, 1.f);
            }
        // Shift by (+10, -2) AND add parallax perturbation (~0.10 L1 RGB SAD) so 0.06 < best < 0.16!
        for (int y = 2; y < h - 2; ++y)
            for (int x = 10; x < w; ++x)
                for (int c = 0; c < 3; ++c) {
                    const float pert = (rng() % 100 < 20) ? 0.14f : 0.01f;
                    b[(y * w + x) * 3 + c] = std::clamp(a[((y + 2) * w + (x - 10)) * 3 + c] + pert, 0.0f, 1.0f);
                }
        int dx = 0, dy = 0;
        const bool ok = e.align_display(a, b, dx, dy, true, pan::Mode::Off);
        check(ok && std::abs(dx - 10) <= 1 && std::abs(dy - (-2)) <= 1,
              "estimate_shift_data threw away valid parallax shift in 0.06..0.16 band");
    }

    // 4. Two-band Sync ambient floor eliminates fine-texture detachment in BOTH Fast & JBU
    {
        constexpr int sw = 320, sh = 192, gw = 80, gh = 48;
        Engine e(Engine::CompositorCanvasTag{}, gw, gh);
        e.configure(sw, sh);
        returnal_fast::ThreadPool pool(4);
        // High-contrast checkerboard (16 vs 240) whose average proxy is 128 -> |src - proxy| = 336!
        std::vector<uint8_t> src(size_t(sw) * sh * 4, 255);
        std::vector<uint8_t> out_old(src.size()), out_new(src.size());
        for (int y = 0; y < sh; ++y)
            for (int x = 0; x < sw; ++x) {
                const uint8_t v = ((x & 1) ^ (y & 1)) ? 240 : 16;
                const size_t o = (size_t(y) * sw + x) * 4;
                src[o + 0] = v; src[o + 1] = v; src[o + 2] = v; src[o + 3] = 255;
            }
        std::vector<float> proxy(size_t(gw) * gh * 3, 0.50f);
        std::vector<float> edit(size_t(gw) * gh * 3, 0.08f); // ~+20 LSB uniform lighting edit
        overlay_extras::OverlayPostView pv{};
        pv.surface_lock = 1;
        for (bool native : {false, true}) {
            e.set_anti_flicker_temporal(false);
            e.compose_edit(edit, proxy, src.data(), sw * 4, out_old.data(), sw * 4,
                           255.0f, 1.0f, native, 0, 0, pool, 0, &pv, true, nullptr);
            e.set_anti_flicker_temporal(true);
            e.compose_edit(edit, proxy, src.data(), sw * 4, out_new.data(), sw * 4,
                           255.0f, 1.0f, native, 0, 0, pool, 0, &pv, true, nullptr);
            double old_lift = 0.0, new_lift = 0.0;
            for (size_t i = 0; i < size_t(sw) * sh; ++i) {
                if (src[i * 4] == 16) {
                    old_lift += double(int(out_old[i * 4]) - 16);
                    new_lift += double(int(out_new[i * 4]) - 16);
                }
            }
            old_lift /= double(size_t(sw) * sh / 2);
            new_lift /= double(size_t(sw) * sh / 2);
            // Legacy dropped fine texture to ~0 LSB; two-band floor retains ~68% (~13-14 LSB)
            check(old_lift < 2.0 && new_lift > 11.0,
                  "two-band Sync floor did not eliminate fine-texture detachment");
        }
        e.set_anti_flicker_temporal(false);
    }

    // 5. Single-pass fused decode_pure_u16_neon works on BOTH uniform and foveated grids
    {
        constexpr int sw = 2880, sh = 1800, gw = 384, gh = 224;
        Engine e(Engine::CompositorCanvasTag{}, gw, gh);
        foveated::Layout fov{};
        foveated::Settings fs{};
        fs.enabled = true; fs.width = 60; fs.height = 60; fs.single = foveated::Single::Grid384;
        check(fov.build(sw, sh, 512, 288, gw, gh, fs, false, true), "foveated test layout build");
        e.configure_layout(sw, sh, &fov);
        e.set_anti_flicker_temporal(true);
        returnal_fast::ThreadPool pool(4);

        const size_t n = size_t(gw) * gh;
        std::vector<float> prev_p(n * 3, 0.40f), cur_p(n * 3, 0.40f);
        std::vector<float> prev_e(n * 3, 0.02f), out_e(n * 3, 0.0f);
        // Zero raw delta (out_zp=0, out_scale=0 on CompositorCanvasTag -> raw edit = 0.0, while prev_edit = 0.02).
        // With foveated Jacobian DC + EMA active, out_e must pull smoothly toward 0.02 instead of dropping to 0.0!
        std::vector<uint16_t> raw_u16(n * 4, 0u);
        e.debug_decode_pure_u16_neon(raw_u16.data(), cur_p.data(), cur_p.data(),
                                     prev_p.data(), prev_e.data(), out_e.data(),
                                     true, 0.30f, pool);
        double mean_out = 0.0;
        for (float v : out_e) mean_out += v;
        mean_out /= double(out_e.size());
        check(mean_out > 0.015, "foveated fused anti-flicker decode did not damp DC/temporal jump");
        e.set_anti_flicker_temporal(false);
    }
}

static void async_640_pan_and_twoband_checks() {
    // 1. Resolution-scaled wide pan tracking on 640x360 (beyond the legacy +-24 cell cap)
    //    plus hard-cut rejection and moderate-parallax apply_threshold regression guard.
    {
        constexpr int gw = 640, gh = 360;
        auto e = std::make_unique<Engine>(Engine::CompositorCanvasTag{}, gw, gh);
        std::vector<float> ref(size_t(gw) * gh * 3), cur(ref.size());
        std::mt19937 rng(6401);
        for (int y = 0; y < gh; ++y) {
            for (int x = 0; x < gw; ++x) {
                // Non-periodic multi-scale scene features (buildings, pillars, horizon, texture)
                // so 1D column/row projections do not cancel out like separable sin(x)*cos(y).
                const float nx = float(x) / float(gw), ny = float(y) / float(gh);
                const float col_feat = 0.20f * std::sin(nx * nx * 27.0f + nx * 5.0f) +
                                       ((x / 37) % 3 == 0 ? 0.14f : -0.06f);
                const float row_feat = 0.18f * std::cos(ny * ny * 19.0f + ny * 4.0f) +
                                       (y > gh / 2 ? -0.10f : 0.10f);
                const float patch = 0.08f * std::sin(float(x) * 0.11f + float(y) * 0.07f);
                const float noise = (float(rng() % 100) - 50.f) * 0.001f;
                const float base = 0.48f + col_feat + row_feat + patch;
                const size_t i = (size_t(y) * gw + x) * 3;
                ref[i + 0] = std::clamp(base + noise, 0.05f, 0.95f);
                ref[i + 1] = std::clamp(base * 0.92f + 0.04f - noise, 0.05f, 0.95f);
                ref[i + 2] = std::clamp(base * 0.85f + 0.08f + noise * 0.5f, 0.05f, 0.95f);
            }
        }
        auto make_shifted = [&](int tdx, int tdy, bool add_parallax) {
            for (int y = 0; y < gh; ++y) {
                for (int x = 0; x < gw; ++x) {
                    const int sx = std::clamp(x - tdx, 0, gw - 1);
                    const int sy = std::clamp(y - tdy, 0, gh - 1);
                    const size_t dst = (size_t(y) * gw + x) * 3;
                    const size_t src = (size_t(sy) * gw + sx) * 3;
                    cur[dst + 0] = ref[src + 0];
                    cur[dst + 1] = ref[src + 1];
                    cur[dst + 2] = ref[src + 2];
                }
            }
            if (add_parallax) {
                // Corrupt 15% of interior pixels to push L1 SAD into [0.16, 0.28) like a real 3D turn.
                for (int y = 90; y < 270; ++y) {
                    for (int x = 140; x < 245; ++x) {
                        const size_t dst = (size_t(y) * gw + x) * 3;
                        cur[dst + 0] = 0.05f; cur[dst + 1] = 0.95f; cur[dst + 2] = 0.05f;
                    }
                }
            }
        };
        // Wide pan dx=-48, dy=+5 (twice the old +-24 limit) must lock cleanly.
        make_shifted(-48, 5, false);
        int dx = 0, dy = 0;
        bool ok = e->estimate_shift_data(ref.data(), cur.data(), dx, dy, true, pan::Mode::Guarded);
        check(ok && std::abs(dx - (-48)) <= 1 && std::abs(dy - 5) <= 1,
              "640x360 wide pan (-48,+5) failed to lock");

        // Wide pan with 3D foreground occluder (SAD in [0.16, 0.28)) must still apply shift, not (0,0).
        make_shifted(-42, 4, true);
        dx = dy = 0;
        ok = e->estimate_shift_data(ref.data(), cur.data(), dx, dy, true, pan::Mode::Guarded);
        check(ok && std::abs(dx - (-42)) <= 2 && std::abs(dy - 4) <= 2,
              "640x360 wide pan with occluder failed or zeroed shift");

        // Medium pan (-20, 0) with occluder (exercises the fixed 0.16->0.20 apply_threshold guard).
        make_shifted(-20, 0, true);
        dx = dy = 0;
        ok = e->estimate_shift_data(ref.data(), cur.data(), dx, dy, true, pan::Mode::Guarded);
        check(ok && std::abs(dx - (-20)) <= 2 && std::abs(dy) <= 1,
              "640x360 medium pan (-20,0) with occluder fell back to (0,0)");

        // True hard cut on 640x360 must STILL be rejected!
        for (float& v : cur) v = float(rng() % 1000) * 0.001f;
        dx = dy = 0;
        ok = e->estimate_shift_data(ref.data(), cur.data(), dx, dy, true, pan::Mode::Guarded);
        check(!ok, "640x360 hard cut was falsely accepted by wide pan search");
    }

    // 2. CPU Async Two-Band Ghost Suppression + Pan-Border Fade + Ambient-Only Continuity
    //    across Fast & JBU and BGRA8 & RGBA16F.
    {
        constexpr int sw = 320, sh = 180, gw = 160, gh = 90;
        Engine e(Engine::CompositorCanvasTag{}, gw, gh);
        e.configure(sw, sh);
        e.set_anti_flicker_temporal(true);
        returnal_fast::ThreadPool pool(4);
        const size_t gn = size_t(gw) * gh * 3;
        std::vector<float> old_proxy(gn, 0.50f), cur_proxy(gn, 0.50f), edit(gn, 0.10f);
        // Sharp localized stale edit spike (+0.45) on a 20x20 patch in the middle.
        for (int y = 35; y < 55; ++y) {
            for (int x = 70; x < 90; ++x) {
                const size_t i = (size_t(y) * gw + x) * 3;
                edit[i + 0] = 0.45f; edit[i + 1] = 0.45f; edit[i + 2] = 0.45f;
                // Foreground moved into this patch on the current frame (bright -> dark mismatch).
                cur_proxy[i + 0] = 0.12f; cur_proxy[i + 1] = 0.12f; cur_proxy[i + 2] = 0.12f;
            }
        }
        // Full-res BGRA8 and RGBA16F matching cur_proxy.
        std::vector<uint8_t> src_u8(size_t(sw) * sh * 4, 255), dst_u8(src_u8.size());
        std::vector<uint16_t> src_f16(size_t(sw) * sh * 4), dst_f16(src_f16.size());
        hexen_hdr::HdrSurfaceParams hdr{};
        hdr.sdr_white_scale = 2.0f;
        hdr.inv_white_scale = 0.5f;
        for (int y = 0; y < sh; ++y) {
            for (int x = 0; x < sw; ++x) {
                const int gx = x / 2, gy = y / 2;
                const float v = cur_proxy[(size_t(gy) * gw + gx) * 3];
                const uint8_t b = uint8_t(std::lround(v * 255.f));
                const size_t o = (size_t(y) * sw + x) * 4;
                src_u8[o + 0] = b; src_u8[o + 1] = b; src_u8[o + 2] = b; src_u8[o + 3] = 255;
                // Approximate perceptual -> linear scRGB for test surface
                const float lin = v * v * hdr.sdr_white_scale;
                const __fp16 lh = (__fp16)lin;
                uint16_t bits; std::memcpy(&bits, &lh, 2);
                const __fp16 oneh = (__fp16)1.0f;
                uint16_t oneb; std::memcpy(&oneb, &oneh, 2);
                src_f16[o + 0] = bits; src_f16[o + 1] = bits; src_f16[o + 2] = bits; src_f16[o + 3] = oneb;
            }
        }
        overlay_extras::OverlayPostView pv{};
        pv.surface_lock = 1;
        for (bool jbu : {false, true}) {
            // (a) Mismatched foreground object: must NOT stamp sharp +0.45 ghost (+115 LSB) AND must NOT blank to 0!
            Engine::AsyncComposeOpts opts{true, false, 0.78f, cur_proxy.data(), cur_proxy.size()};
            e.compose_edit(edit, old_proxy, src_u8.data(), sw * 4, dst_u8.data(), sw * 4,
                           255.f, 1.0f, jbu, 0, 0, pool, 0, &pv, true, nullptr, 0.f, 0.f, opts);
            const size_t mid = (size_t(90) * sw + 160) * 4; // inside mismatched patch (gx=80, gy=45)
            const int mid_delta = int(dst_u8[mid]) - int(src_u8[mid]);
            // Legacy sharp ghost at 68% would be +78 LSB (+115 at 100%); smooth blurred ambient is ~+35..52 LSB.
            check(mid_delta >= 12 && mid_delta <= 60,
                  "Async BGRA8 mismatched object either ghosted or detached");

            // (b) Ambient-only continuous fallback: zero sharp spike, smooth ambient continuity across frame.
            Engine::AsyncComposeOpts amb_opts{true, true, 0.78f, cur_proxy.data(), cur_proxy.size()};
            e.compose_edit(edit, old_proxy, src_u8.data(), sw * 4, dst_u8.data(), sw * 4,
                           255.f * 0.78f, 1.0f, jbu, 0, 0, pool, 0, &pv, true, nullptr, 0.f, 0.f, amb_opts);
            const int amb_delta = int(dst_u8[mid]) - int(src_u8[mid]);
            check(amb_delta >= 10 && amb_delta <= 55,
                  "Async BGRA8 ambient_only either stamped sharp spike or blanked");

            // (c) RGBA16F HDR path: both two-band mismatch and ambient_only stay finite and ghost-free.
            e.compose_edit_rgba16f(edit, old_proxy, reinterpret_cast<const uint8_t*>(src_f16.data()), sw * 8,
                                   reinterpret_cast<uint8_t*>(dst_f16.data()), sw * 8,
                                   255.f, 1.0f, jbu, 0, 0, hdr, pool, 0, &pv, true, nullptr, 0.f, 0.f, opts);
            __fp16 out_h, in_h;
            std::memcpy(&out_h, &dst_f16[mid], 2);
            std::memcpy(&in_h, &src_f16[mid], 2);
            check(std::isfinite(float(out_h)) && float(out_h) > float(in_h) && float(out_h) < float(in_h) + 0.35f,
                  "Async RGBA16F mismatched object either ghosted or detached");

            e.compose_edit_rgba16f(edit, old_proxy, reinterpret_cast<const uint8_t*>(src_f16.data()), sw * 8,
                                   reinterpret_cast<uint8_t*>(dst_f16.data()), sw * 8,
                                   255.f * 0.78f, 1.0f, jbu, 0, 0, hdr, pool, 0, &pv, true, nullptr, 0.f, 0.f, amb_opts);
            std::memcpy(&out_h, &dst_f16[mid], 2);
            check(std::isfinite(float(out_h)) && float(out_h) > float(in_h) && float(out_h) < float(in_h) + 0.35f,
                  "Async RGBA16F ambient_only either ghosted or blanked");
        }
        e.set_anti_flicker_temporal(false);
    }

    // 3. Multi-layer 3D strafe parallax (foreground +88c vs background +12c) + hard-cut rejection
    //    + self-verified color-guided disocclusion fill (both Fast and JBU).
    {
        constexpr int gw = 640, gh = 360;
        const size_t n = size_t(gw) * size_t(gh) * 3;
        std::vector<float> ref(n), cur(n), edit(n);
        std::mt19937 rng(7742);
        auto bg_rgb = [](int x, int y, float out[3]) {
            const float nx = float(x) / float(gw), ny = float(y) / float(gh);
            const float c0 = 0.45f + 0.20f * std::sin(nx * nx * 25.0f + nx * 4.0f) + ((x / 29) % 3 == 0 ? 0.12f : -0.07f);
            const float r0 = 0.16f * std::cos(ny * ny * 17.0f + ny * 3.0f) + (y > gh / 2 ? -0.08f : 0.08f);
            const float p0 = 0.09f * std::sin(float(x) * 0.13f - float(y) * 0.09f);
            out[0] = std::clamp(c0 + r0 + p0, 0.08f, 0.92f);
            out[1] = std::clamp(0.88f * (c0 + r0) + 0.06f - p0 * 0.6f, 0.08f, 0.92f);
            out[2] = std::clamp(0.80f * (c0 - r0 * 0.4f) + 0.12f + p0 * 0.4f, 0.08f, 0.92f);
        };
        auto fg_rgb = [](int lx, int ly, float out[3]) {
            // Textured green sleeve cloth (vertical folds + cross-weave)
            const float fold = 0.10f * std::sin(float(lx) * 0.27f + float(ly) * 0.05f) +
                               0.06f * std::cos(float(ly) * 0.19f);
            out[0] = std::clamp(0.24f + fold * 0.6f, 0.05f, 0.90f);
            out[1] = std::clamp(0.56f + fold, 0.10f, 0.95f);
            out[2] = std::clamp(0.18f + fold * 0.5f, 0.05f, 0.90f);
        };
        const int fg_x0 = 200, fg_x1 = 340, fg_y0 = 70, fg_y1 = 270;
        for (int y = 0; y < gh; ++y) {
            for (int x = 0; x < gw; ++x) {
                const size_t i = (size_t(y) * gw + x) * 3;
                const bool in_fg = (x >= fg_x0 && x < fg_x1 && y >= fg_y0 && y < fg_y1);
                if (in_fg) {
                    fg_rgb(x - fg_x0, y - fg_y0, &ref[i]);
                    edit[i + 0] = -0.04f; edit[i + 1] = -0.22f; edit[i + 2] = -0.02f;
                } else {
                    bg_rgb(x, y, &ref[i]);
                    edit[i + 0] = +0.05f; edit[i + 1] = +0.04f; edit[i + 2] = +0.02f;
                }
            }
        }
        // Shift background by (+12, -1) and foreground green sleeve by (+88, -3): +76 cells parallax!
        const int bg_dx = 12, bg_dy = -1, fg_dx = 88, fg_dy = -3;
        for (int y = 0; y < gh; ++y) {
            for (int x = 0; x < gw; ++x) {
                const size_t i = (size_t(y) * gw + x) * 3;
                const int fx = x - fg_dx, fy = y - fg_dy;
                if (fx >= fg_x0 && fx < fg_x1 && fy >= fg_y0 && fy < fg_y1) {
                    fg_rgb(fx - fg_x0, fy - fg_y0, &cur[i]);
                } else {
                    bg_rgb(std::clamp(x - bg_dx, 0, gw - 1), std::clamp(y - bg_dy, 0, gh - 1), &cur[i]);
                }
            }
        }
        returnal_fast::ThreadPool pool(4);
        universal_teacher::LocalMotion field;
        const auto cs = field.estimate_coarse(ref, cur, gw, gh, bg_dx, bg_dy, pool);
        check(cs.coherent && cs.has_parallax,
              "estimate_coarse failed to detect +76c foreground/background 3D strafe parallax");
        check(field.build_multilayer(ref, edit, cur, gw, gh, bg_dx, bg_dy, pool),
              "build_multilayer failed on 3D strafe parallax scene");
        // Verify BOTH shifted foreground sleeve center and shifted background retain their true edits!
        const int test_fg_x = (fg_x0 + fg_x1) / 2 + fg_dx;
        const int test_fg_y = (fg_y0 + fg_y1) / 2 + fg_dy;
        const float* fg_e = field.row(edit.data(), test_fg_y, gw * 3, false) + test_fg_x * 3;
        const float* bg_e = field.row(edit.data(), 180, gw * 3, false) + 80 * 3;
        check(fg_e[1] < -0.18f, "build_multilayer failed to warp +88c foreground green sleeve edit");
        check(bg_e[1] > +0.02f, "build_multilayer failed to preserve +12c background edit");
        // Verify geometric Forward-Backward occlusion detection catches the newly revealed strip
        // behind the moved foreground box (x in [212..288], y=170) instead of stamping the green sleeve edit!
        const float* disocc_e = field.row(edit.data(), 170, gw * 3, false) + 250 * 3;
        check(disocc_e[1] > -0.05f, "FB-consistency failed to suppress sleeve ghost on newly disoccluded background");

        // 3b. Exposure / cloud shadow invariance (-25% global brightness drop + +76c parallax):
        std::vector<float> cur_dark(n);
        for (size_t i = 0; i < n; ++i) cur_dark[i] = std::max(0.02f, cur[i] * 0.75f);
        const auto cs_dark = field.estimate_coarse(ref, cur_dark, gw, gh, bg_dx, bg_dy, pool);
        check(cs_dark.coherent && cs_dark.has_parallax,
              "Census+ZeroMean coarse matcher failed under -25% global exposure shift");
        check(field.build_multilayer(ref, edit, cur_dark, gw, gh, bg_dx, bg_dy, pool),
              "build_multilayer failed under -25% global exposure shift");
        const float* dark_fg_e = field.row(edit.data(), test_fg_y, gw * 3, false) + test_fg_x * 3;
        const float* dark_bg_e = field.row(edit.data(), 180, gw * 3, false) + 80 * 3;
        check(dark_fg_e[1] < -0.18f && dark_bg_e[1] > +0.02f,
              "DIS-Census tracker lost foreground/background lock under -25% exposure shift");

        // 3c. Framewarp Lens radial zoom (walking forward, 1.08x expansion, global dx=dy=0):
        std::vector<float> cur_zoom(n), ref_bg(n), edit_zoom(n);
        for (int y = 0; y < gh; ++y) {
            for (int x = 0; x < gw; ++x) {
                const size_t i = (size_t(y) * gw + x) * 3;
                bg_rgb(x, y, &ref_bg[i]);
                edit_zoom[i + 0] = 0.08f * std::sin(float(x) * 0.05f);
                edit_zoom[i + 1] = 0.08f * std::cos(float(y) * 0.05f);
                edit_zoom[i + 2] = 0.04f;
            }
        }
        auto sample_bg_f = [&](float fx, float fy, float out[3]) {
            const float cx = std::clamp(fx, 0.f, float(gw - 1));
            const float cy = std::clamp(fy, 0.f, float(gh - 1));
            const int x0 = int(cx), y0 = int(cy);
            const int x1 = std::min(gw - 1, x0 + 1), y1 = std::min(gh - 1, y0 + 1);
            const float wx = cx - x0, wy = cy - y0;
            for (int c = 0; c < 3; ++c) {
                const float t0 = ref_bg[(size_t(y0) * gw + x0) * 3 + c] * (1 - wx) + ref_bg[(size_t(y0) * gw + x1) * 3 + c] * wx;
                const float t1 = ref_bg[(size_t(y1) * gw + x0) * 3 + c] * (1 - wx) + ref_bg[(size_t(y1) * gw + x1) * 3 + c] * wx;
                out[c] = t0 * (1 - wy) + t1 * wy;
            }
        };
        const float cx0 = 0.5f * gw, cy0 = 0.5f * gh;
        for (int y = 0; y < gh; ++y) {
            for (int x = 0; x < gw; ++x) {
                // Cur expands outward by 1.07x -> source in ref is closer to center: sx = cx + (x-cx)/1.07
                const float sx = cx0 + (float(x) - cx0) / 1.07f;
                const float sy = cy0 + (float(y) - cy0) / 1.07f;
                sample_bg_f(sx, sy, &cur_zoom[(size_t(y) * gw + x) * 3]);
            }
        }
        check(universal_teacher::LocalMotion::has_local_mismatch(ref_bg, cur_zoom, gw, gh, 0, 0),
              "has_local_mismatch missed radial zoom with global (0,0)");
        field.clear_temporal_coarse();
        const auto cs_zoom = field.estimate_coarse(ref_bg, cur_zoom, gw, gh, 0, 0, pool);
        check(cs_zoom.coherent && cs_zoom.has_lens_motion && cs_zoom.lens_z > 8.0f,
              "Framewarp Lens fit failed to detect radial zoom expansion");
        check(field.build_multilayer(ref_bg, edit_zoom, cur_zoom, gw, gh, 0, 0, pool),
              "build_multilayer failed on radial zoom");
        double zoom_err_before = 0.0, zoom_err_after = 0.0;
        int z_cnt = 0;
        for (int y = 40; y < gh - 40; y += 4) {
            const float* wp = field.row(ref_bg.data(), y, gw * 3, true);
            for (int x = 60; x < gw - 60; x += 4) {
                const size_t i = (size_t(y) * gw + x) * 3;
                zoom_err_before += std::fabs(cur_zoom[i + 1] - ref_bg[i + 1]);
                zoom_err_after  += std::fabs(cur_zoom[i + 1] - wp[x * 3 + 1]);
                ++z_cnt;
            }
        }
        check(zoom_err_after < zoom_err_before * 0.25,
              "DIS + Lens radial zoom warp did not cut outer-edge alignment error by >75%");

        // 3d. Framewarp Lens camera roll (+4.0 deg around center, global dx=dy=0):
        std::vector<float> cur_roll(n);
        const float ang = 4.0f * 3.14159265f / 180.0f;
        const float ca = std::cos(ang), sa = std::sin(ang);
        for (int y = 0; y < gh; ++y) {
            for (int x = 0; x < gw; ++x) {
                const float rx = float(x) - cx0, ry = float(y) - cy0;
                const float sx = cx0 + (ca * rx + sa * ry);
                const float sy = cy0 + (-sa * rx + ca * ry);
                sample_bg_f(sx, sy, &cur_roll[(size_t(y) * gw + x) * 3]);
            }
        }
        field.clear_temporal_coarse();
        const auto cs_roll = field.estimate_coarse(ref_bg, cur_roll, gw, gh, 0, 0, pool);
        check(cs_roll.coherent && cs_roll.has_lens_motion && std::fabs(cs_roll.lens_r) > 6.0f,
              "Framewarp Lens fit failed to detect camera roll");
        check(field.build_multilayer(ref_bg, edit_zoom, cur_roll, gw, gh, 0, 0, pool),
              "build_multilayer failed on camera roll");
        double roll_err_before = 0.0, roll_err_after = 0.0;
        for (int y = 40; y < gh - 40; y += 4) {
            const float* wp = field.row(ref_bg.data(), y, gw * 3, true);
            for (int x = 60; x < gw - 60; x += 4) {
                const size_t i = (size_t(y) * gw + x) * 3;
                roll_err_before += std::fabs(cur_roll[i + 1] - ref_bg[i + 1]);
                roll_err_after  += std::fabs(cur_roll[i + 1] - wp[x * 3 + 1]);
            }
        }
        check(roll_err_after < roll_err_before * 0.25,
              "DIS + Lens camera roll warp did not cut alignment error by >75%");

        // 3e. Stationary-camera fast foreground object (+52c while global camera dx=dy=0)
        //     plus temporal velocity seeding, sudden reversal, and Framewarp ExternalSeed:
        auto make_fg_frame = [&](int shift_x, std::vector<float>& out_img) {
            out_img.resize(n);
            for (int y = 0; y < gh; ++y) {
                for (int x = 0; x < gw; ++x) {
                    const size_t i = (size_t(y) * gw + x) * 3;
                    const int fx = x - shift_x;
                    if (fx >= fg_x0 && fx < fg_x1 && y >= fg_y0 && y < fg_y1)
                        fg_rgb(fx - fg_x0, y - fg_y0, &out_img[i]);
                    else
                        bg_rgb(x, y, &out_img[i]);
                }
            }
        };
        std::vector<float> cur_f1, cur_f2, cur_rev;
        make_fg_frame(52, cur_f1);
        make_fg_frame(104, cur_f2);
        make_fg_frame(-48, cur_rev);
        check(universal_teacher::LocalMotion::has_local_mismatch(ref, cur_f1, gw, gh, 0, 0),
              "has_local_mismatch missed fast foreground object on stationary camera");
        field.clear_temporal_coarse();
        universal_teacher::LocalMotion::ExternalSeed ext{};
        ext.dx[7] = 52.0f; ext.dy[7] = 0.0f; ext.valid_mask = (1u << 7);
        const auto cs_f1 = field.estimate_coarse(ref, cur_f1, gw, gh, 0, 0, pool, 100.0, 133.0, &ext);
        check(cs_f1.coherent && cs_f1.has_parallax, "Stationary-camera +52c foreground object missed");
        check(field.build_multilayer(ref, edit, cur_f1, gw, gh, 0, 0, pool), "Stationary-camera warp failed");
        check(field.row(edit.data(), 170, gw * 3, false)[((fg_x0 + fg_x1) / 2 + 52) * 3 + 1] < -0.18f,
              "Stationary-camera +52c foreground edit detached");
        // Temporal extrapolation to +104c at t=166ms (2x age)
        const auto cs_f2 = field.estimate_coarse(ref, cur_f2, gw, gh, 0, 0, pool, 100.0, 166.0);
        check(cs_f2.coherent && cs_f2.has_parallax, "Temporal-seeded +104c object missed");
        check(field.build_multilayer(ref, edit, cur_f2, gw, gh, 0, 0, pool), "Temporal-seeded +104c warp failed");
        check(field.row(edit.data(), 170, gw * 3, false)[((fg_x0 + fg_x1) / 2 + 104) * 3 + 1] < -0.18f,
              "Temporal-seeded +104c foreground edit detached");
        // Instant reversal to -48c at t=199ms
        const auto cs_rev = field.estimate_coarse(ref, cur_rev, gw, gh, 0, 0, pool, 100.0, 199.0);
        check(cs_rev.coherent && cs_rev.has_parallax, "Instant reversal -48c object missed");
        check(field.build_multilayer(ref, edit, cur_rev, gw, gh, 0, 0, pool), "Instant reversal warp failed");
        check(field.row(edit.data(), 170, gw * 3, false)[((fg_x0 + fg_x1) / 2 - 48) * 3 + 1] < -0.18f,
              "Instant reversal -48c foreground edit detached");

        // Hard-cut control must still return coherent == false.
        std::vector<float> cut_cur(n);
        for (float& v : cut_cur) v = float(rng() % 1000) * 0.001f;
        const auto cs_cut = field.estimate_coarse(ref, cut_cur, gw, gh, 0, 0, pool);
        check(!cs_cut.coherent, "estimate_coarse falsely accepted random hard cut");
    }

    {
        // Color-guided disocclusion fill: newly exposed green-sleeve border borrows olive edit from
        // adjacent matched green sleeve cells in both Fast and JBU modes.
        constexpr int sw = 320, sh = 180, gw = 160, gh = 90;
        Engine e(Engine::CompositorCanvasTag{}, gw, gh);
        e.configure(sw, sh);
        e.set_anti_flicker_temporal(true);
        returnal_fast::ThreadPool pool(4);
        const size_t gn = size_t(gw) * gh * 3;
        std::vector<float> old_p(gn), cur_p(gn), edit(gn);
        for (int y = 0; y < gh; ++y) {
            for (int x = 0; x < gw; ++x) {
                const size_t i = (size_t(y) * gw + x) * 3;
                const bool old_g = (x >= 40 && x < 80 && y >= 20 && y < 70);
                const bool cur_g = (x >= 40 && x < 84 && y >= 20 && y < 70); // 4-cell disoccluded sleeve edge!
                old_p[i + 0] = old_g ? 0.25f : 0.65f;
                old_p[i + 1] = old_g ? 0.58f : 0.62f;
                old_p[i + 2] = old_g ? 0.20f : 0.58f;
                cur_p[i + 0] = cur_g ? 0.25f : 0.65f;
                cur_p[i + 1] = cur_g ? 0.58f : 0.62f;
                cur_p[i + 2] = cur_g ? 0.20f : 0.58f;
                edit[i + 0]  = old_g ? -0.04f : +0.10f;
                edit[i + 1]  = old_g ? -0.22f : +0.10f;
                edit[i + 2]  = old_g ? -0.02f : +0.10f;
            }
        }
        std::vector<uint8_t> src_u8(size_t(sw) * sh * 4, 255), dst_u8(src_u8.size());
        for (int y = 0; y < sh; ++y) {
            for (int x = 0; x < sw; ++x) {
                const size_t gi = (size_t(y / 2) * gw + (x / 2)) * 3;
                const size_t o = (size_t(y) * sw + x) * 4;
                src_u8[o + 0] = uint8_t(std::lround(cur_p[gi + 2] * 255.f));
                src_u8[o + 1] = uint8_t(std::lround(cur_p[gi + 1] * 255.f));
                src_u8[o + 2] = uint8_t(std::lround(cur_p[gi + 0] * 255.f));
                src_u8[o + 3] = 255;
            }
        }
        overlay_extras::OverlayPostView pv{};
        pv.surface_lock = 1;
        Engine::AsyncComposeOpts opts{true, false, 0.78f, cur_p.data(), cur_p.size()};
        for (bool jbu : {false, true}) {
            e.compose_edit(edit, old_p, src_u8.data(), sw * 4, dst_u8.data(), sw * 4,
                           255.f, 1.0f, jbu, 0, 0, pool, 0, &pv, true, nullptr, 0.f, 0.f, opts);
            // Sample inside the newly disoccluded sleeve edge (gx=82, gy=45 -> x=164, y=90)
            const size_t o = (size_t(90) * sw + 164) * 4;
            const int g_delta = int(dst_u8[o + 1]) - int(src_u8[o + 1]);
            check(g_delta < -25, "color-guided disocclusion fill did not inherit green sleeve shading");
        }
        e.set_anti_flicker_temporal(false);
    }

    // 4. Display-side Async temporal stabilizer: damps 12.5 Hz NPU keyframe strobe & warp shimmer
    //    on static/tracked regions while staying ghost-free on moving objects and hard cuts.
    {
        constexpr int sw = 320, sh = 180, gw = 160, gh = 90;
        Engine e(Engine::CompositorCanvasTag{}, gw, gh);
        e.configure(sw, sh);
        e.set_anti_flicker_temporal(true);
        returnal_fast::ThreadPool pool(4);
        const size_t gn = size_t(gw) * gh * 3;
        std::vector<float> proxy(gn), edit_a(gn, 0.04f), edit_b(gn, 0.10f); // +15 LSB NPU keyframe jump!
        for (int y = 0; y < gh; ++y)
            for (int x = 0; x < gw; ++x) {
                const size_t i = (size_t(y) * gw + x) * 3;
                const float v = std::clamp(0.45f + 0.15f * std::sin(float(x) * 0.17f) + 0.12f * std::cos(float(y) * 0.13f), 0.1f, 0.9f);
                proxy[i + 0] = v; proxy[i + 1] = v * 0.92f; proxy[i + 2] = v * 0.85f;
            }
        std::vector<uint8_t> src(size_t(sw) * sh * 4, 255), out1(src.size()), out2(src.size()), out_cut(src.size());
        for (int y = 0; y < sh; ++y)
            for (int x = 0; x < sw; ++x) {
                const size_t gi = (size_t(y / 2) * gw + (x / 2)) * 3;
                const size_t o = (size_t(y) * sw + x) * 4;
                src[o + 0] = uint8_t(std::lround(proxy[gi + 2] * 255.f));
                src[o + 1] = uint8_t(std::lround(proxy[gi + 1] * 255.f));
                src[o + 2] = uint8_t(std::lround(proxy[gi + 0] * 255.f));
                src[o + 3] = 255;
            }
        overlay_extras::OverlayPostView pv{};
        pv.surface_lock = 1;
        Engine::AsyncComposeOpts opts{true, false, 0.78f, proxy.data(), proxy.size()};
        // Frame 1: NPU Edit A (+0.04 -> ~+10 LSB)
        e.compose_edit(edit_a, proxy, src.data(), sw * 4, out1.data(), sw * 4,
                       255.f, 1.0f, false, 0, 0, pool, 0, &pv, true, nullptr, 0.f, 0.f, opts);
        // Frame 2: Fresh NPU Edit B (+0.10 -> +15.3 LSB raw jump on identical scene!)
        e.compose_edit(edit_b, proxy, src.data(), sw * 4, out2.data(), sw * 4,
                       255.f, 1.0f, false, 0, 0, pool, 0, &pv, true, nullptr, 0.f, 0.f, opts);
        double mean_jump = 0.0;
        for (size_t i = 0; i < size_t(sw) * sh; ++i)
            mean_jump += std::fabs(double(out2[i * 4 + 1]) - double(out1[i * 4 + 1]));
        mean_jump /= double(size_t(sw) * sh);
        // Raw unstabilized jump is ~15.3 LSB; display temporal DC + EMA must damp > 65% of the 1-frame pop!
        check(mean_jump < 5.5, "Async display temporal stabilizer did not damp 12.5 Hz NPU keyframe jump");

        // Frame 3: Hard scene cut (completely different dark uniform scene) -> must reset immediately (0 lag)!
        std::vector<float> cut_p(gn, 0.12f);
        std::vector<uint8_t> src_cut(src.size(), 31);
        for (size_t i = 0; i < size_t(sw) * sh; ++i) src_cut[i * 4 + 3] = 255;
        Engine::AsyncComposeOpts cut_opts{true, false, 0.78f, cut_p.data(), cut_p.size()};
        e.compose_edit(edit_b, cut_p, src_cut.data(), sw * 4, out_cut.data(), sw * 4,
                       255.f, 1.0f, false, 0, 0, pool, 0, &pv, true, nullptr, 0.f, 0.f, cut_opts);
        const int cut_lift = int(out_cut[(size_t(90) * sw + 160) * 4 + 1]) - 31;
        check(cut_lift >= 22, "Async display temporal stabilizer carried stale history across a hard scene cut");
        e.set_anti_flicker_temporal(false);
    }
}

static void check_pyramid_recycled_buffer_384() {
    // Regression test for Step 2: recycled ref buffer at 384x224 sharing the exact same
    // memory address AND identical column-0 pixels (where n/32 == 8064 == 7*row_stride
    // used to cause hash_proxy to collide and silently reuse the stale pyramid!).
    constexpr int gw = 384, gh = 224;
    constexpr size_t n = size_t(gw) * size_t(gh) * 3u;
    returnal_fast::ThreadPool pool(4);

    auto make_scene = [&](std::vector<float>& dst_proxy, std::vector<float>& dst_edit,
                          int obj_x, int obj_y, float obj_tint) {
        dst_proxy.resize(n);
        dst_edit.resize(n);
        for (int y = 0; y < gh; ++y) {
            for (int x = 0; x < gw; ++x) {
                const size_t i = (size_t(y) * size_t(gw) + size_t(x)) * 3u;
                // Identical textured background everywhere (including column x=0 and last pixel!).
                const float bg = 0.25f + 0.20f * std::sin(float(x) * 0.17f) * std::cos(float(y) * 0.19f);
                dst_proxy[i + 0] = bg;
                dst_proxy[i + 1] = bg * 0.92f;
                dst_proxy[i + 2] = bg * 0.85f;
                dst_edit[i + 0] = 0.04f;
                dst_edit[i + 1] = 0.02f;
                dst_edit[i + 2] = -0.02f;
                // Interior moving object strictly away from x=0 and last pixel!
                if (x >= obj_x && x < obj_x + 48 && y >= obj_y && y < obj_y + 64) {
                    const float u = float(x - obj_x), v = float(y - obj_y);
                    const float tex = 0.35f + 0.30f * std::sin(u * 0.33f + obj_tint) * std::cos(v * 0.29f);
                    dst_proxy[i + 0] = std::clamp(0.15f + 0.40f * obj_tint + 0.30f * tex, 0.05f, 0.95f);
                    dst_proxy[i + 1] = std::clamp(0.50f + 0.30f * tex, 0.05f, 0.95f);
                    dst_proxy[i + 2] = std::clamp(0.20f + 0.25f * (1.0f - tex), 0.05f, 0.95f);
                    dst_edit[i + 0] = -0.09f;
                    dst_edit[i + 1] = +0.16f;
                    dst_edit[i + 2] = -0.06f;
                }
            }
        }
    };

    std::vector<float> recycled_ref, recycled_edit, cur_a, cur_b, dummy_edit;
    make_scene(recycled_ref, recycled_edit, 60, 70, 0.1f);
    make_scene(cur_a, dummy_edit, 76, 70, 0.1f);
    const float* orig_ptr = recycled_ref.data();

    universal_teacher::LocalMotion reused_lm, fresh_lm;
    // Frame 1 (ready_seq = 1): populates ref_pyr_
    reused_lm.estimate_coarse(recycled_ref, cur_a, gw, gh, 0, 0, pool, 16.0, 64.0, nullptr, 1);
    check(reused_lm.build_multilayer(recycled_ref, recycled_edit, cur_a, gw, gh, 0, 0, pool, 1),
          "recycled test frame 1 failed");

    // Frame 2 (ready_seq = 2): overwrite recycled_ref IN PLACE with completely moved object,
    // keeping address identical AND x=0 column + last element 100% identical!
    make_scene(recycled_ref, recycled_edit, 220, 90, 0.7f);
    make_scene(cur_b, dummy_edit, 236, 90, 0.7f);
    check(recycled_ref.data() == orig_ptr, "expected in-place buffer reuse");

    // Clear temporal coarse on both so only pyramid caching is compared
    reused_lm.clear_temporal_coarse();
    // First warm reused_lm again at seq=1, then overwrite in place at seq=2 without clearing!
    std::vector<float> ref1, edit1;
    make_scene(ref1, edit1, 60, 70, 0.1f);
    std::memcpy(recycled_ref.data(), ref1.data(), n * sizeof(float));
    std::memcpy(recycled_edit.data(), edit1.data(), n * sizeof(float));
    reused_lm.estimate_coarse(recycled_ref, cur_a, gw, gh, 0, 0, pool, 16.0, 64.0, nullptr, 1);
    reused_lm.build_multilayer(recycled_ref, recycled_edit, cur_a, gw, gh, 0, 0, pool, 1);

    // Overwrite exact same buffer with scene B and advance ready_seq -> 2
    std::vector<float> fresh_ref, fresh_edit;
    make_scene(fresh_ref, fresh_edit, 220, 90, 0.7f);
    std::memcpy(recycled_ref.data(), fresh_ref.data(), n * sizeof(float));
    std::memcpy(recycled_edit.data(), fresh_edit.data(), n * sizeof(float));

    reused_lm.estimate_coarse(recycled_ref, cur_b, gw, gh, 0, 0, pool, 100.0, 300.0, nullptr, 2);
    check(reused_lm.build_multilayer(recycled_ref, recycled_edit, cur_b, gw, gh, 0, 0, pool, 2),
          "recycled test frame 2 failed");

    fresh_lm.estimate_coarse(fresh_ref, cur_b, gw, gh, 0, 0, pool, 100.0, 300.0, nullptr, 2);
    check(fresh_lm.build_multilayer(fresh_ref, fresh_edit, cur_b, gw, gh, 0, 0, pool, 2),
          "fresh test frame 2 failed");

    float max_diff = 0.0f;
    for (int y = 0; y < gh; ++y) {
        const float* ra = reused_lm.row(recycled_edit.data(), y, gw * 3, false);
        const float* rb = fresh_lm.row(fresh_edit.data(), y, gw * 3, false);
        for (int k = 0; k < gw * 3; ++k) {
            max_diff = std::max(max_diff, std::fabs(ra[k] - rb[k]));
        }
    }
    check(max_diff == 0.0f, "Recycled buffer with identical edge values diverged from fresh buffer!");

    // Sequence restart test: ready_seq drops back to 1 after flush/restart on different content!
    std::memcpy(recycled_ref.data(), ref1.data(), n * sizeof(float));
    std::memcpy(recycled_edit.data(), edit1.data(), n * sizeof(float));
    reused_lm.estimate_coarse(recycled_ref, cur_a, gw, gh, 0, 0, pool, 400.0, 600.0, nullptr, 1);
    check(reused_lm.build_multilayer(recycled_ref, recycled_edit, cur_a, gw, gh, 0, 0, pool, 1),
          "sequence restart frame failed");
    universal_teacher::LocalMotion fresh_restart;
    fresh_restart.estimate_coarse(ref1, cur_a, gw, gh, 0, 0, pool, 400.0, 600.0, nullptr, 1);
    check(fresh_restart.build_multilayer(ref1, edit1, cur_a, gw, gh, 0, 0, pool, 1),
          "fresh restart frame failed");
    float restart_diff = 0.0f;
    for (int y = 0; y < gh; ++y) {
        const float* ra = reused_lm.row(recycled_edit.data(), y, gw * 3, false);
        const float* rb = fresh_restart.row(edit1.data(), y, gw * 3, false);
        for (int k = 0; k < gw * 3; ++k) {
            restart_diff = std::max(restart_diff, std::fabs(ra[k] - rb[k]));
        }
    }
    check(restart_diff == 0.0f, "Sequence restart failed to invalidate cached reference pyramid!");
}

static void check_text_only_hud_guard() {
    constexpr int w = 1443, h = 900; // odd width exercises NEON + scalar tail
    constexpr int gw = 320, gh = 180;
    Engine e(Engine::CompositorCanvasTag{}, gw, gh);
    e.configure(w, h);
    returnal_fast::ThreadPool pool(4);
    auto is_glyph = [](int x, int y, int x0, int y0, int cap_h) -> bool {
        if (y < y0 || y >= y0 + cap_h || x < x0) return false;
        const int cw = std::max(10, int(std::lround(cap_h * 0.68)));
        const int adv = cw + std::max(4, cap_h / 5);
        const int st = std::max(2, int(std::lround(cap_h * 0.125)));
        const int gi = (x - x0) / adv, lx = (x - x0) - gi * adv, ly = y - y0;
        if (gi < 0 || gi >= 8 || lx >= cw) return false;
        const int my = (cap_h - st) / 2;
        return lx < st || lx >= cw - st || (ly >= my && ly < my + st); // 'H'
    };

    // 1. SDR: HUD Guard Off byte-exact + white letters over bright cloud (195) protected >=93% + cloud/wall removed <=2%
    std::vector<uint8_t> src(size_t(w) * h * 4);
    std::vector<uint8_t> text_mask(size_t(w) * h, 0);
    for (int y = 0; y < h; ++y) {
        uint8_t* r = src.data() + size_t(y) * w * 4;
        for (int x = 0; x < w; ++x) {
            uint8_t v = (y < h / 2) ? uint8_t(232 + int(6 * std::sin(x * 0.01 + y * 0.01))) : 192;
            if (is_glyph(x, y, 120, 560, 24) || is_glyph(x, y, 120, 680, 60)) {
                v = 252;
                text_mask[size_t(y) * w + x] = 1;
            }
            r[x * 4 + 0] = r[x * 4 + 1] = r[x * 4 + 2] = v; r[x * 4 + 3] = 255;
        }
    }
    std::vector<float> proxy;
    e.downsample_proxy(src.data(), w * 4, proxy, pool);
    std::vector<float> edit(proxy.size(), -0.12f);
    std::vector<uint8_t> out_off0(src.size()), out_off1(src.size()), out_leg(src.size()), out_new(src.size());
    overlay_extras::OverlayPostView pv_off{}, pv_leg{}, pv_new{};
    pv_leg.hud_guard = true; pv_leg.legacy_hud = true;
    pv_new.hud_guard = true; pv_new.legacy_hud = false;
    e.compose_edit(edit, proxy, src.data(), w * 4, out_off0.data(), w * 4, 255.f, 1.35f, false, 0, 0, pool, 0, nullptr);
    e.compose_edit(edit, proxy, src.data(), w * 4, out_off1.data(), w * 4, 255.f, 1.35f, false, 0, 0, pool, 0, &pv_off);
    check(out_off0 == out_off1, "SDR HUD Guard Off must be byte-exact");
    e.compose_edit(edit, proxy, src.data(), w * 4, out_leg.data(), w * 4, 255.f, 1.35f, false, 0, 0, pool, 0, &pv_leg);
    e.compose_edit(edit, proxy, src.data(), w * 4, out_new.data(), w * 4, 255.f, 1.35f, false, 0, 0, pool, 0, &pv_new);

    double txt_off = 0, txt_leg = 0, txt_new = 0, cld_off = 0, cld_leg = 0, cld_new = 0;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t o = (size_t(y) * w + x) * 4;
            if (text_mask[size_t(y) * w + x]) {
                txt_off += std::abs(int(out_off0[o]) - int(src[o]));
                txt_leg += std::abs(int(out_leg[o]) - int(src[o]));
                txt_new += std::abs(int(out_new[o]) - int(src[o]));
            } else if (y < h / 2 - 40) {
                cld_off += std::abs(int(out_off0[o]) - int(src[o]));
                cld_leg += std::abs(int(out_leg[o]) - int(src[o]));
                cld_new += std::abs(int(out_new[o]) - int(src[o]));
            }
        }
    }
    const double sdr_txt_kept = (1.0 - txt_new / txt_off) / (1.0 - txt_leg / txt_off);
    const double sdr_cld_rem_new = 1.0 - cld_new / cld_off;
    const double sdr_cld_rem_leg = 1.0 - cld_leg / cld_off;
    check(sdr_txt_kept >= 0.93, "SDR text-only HUD guard kept < 93% of legacy text protection");
    check(sdr_cld_rem_leg > 0.50 && sdr_cld_rem_new <= 0.02, "SDR bright cloud removal did not drop <= 2%");

    // 2. HDR: HUD Guard Off byte-exact + white letters over 0.25x mid protected >=93% + cloud (0.9x) removed <=2%
    const auto hdr = hexen_hdr::HdrSurfaceParams::from_nits(160.0f);
    std::vector<uint8_t> hsrc(size_t(w) * h * 8);
    __fp16* hf = reinterpret_cast<__fp16*>(hsrc.data());
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            float m = (y < h / 2) ? (0.90f + 0.08f * std::sin(x * 0.01f + y * 0.01f)) : 0.25f;
            if (text_mask[size_t(y) * w + x]) m = 1.00f;
            const float L = m * hdr.sdr_white_scale;
            const size_t o = (size_t(y) * w + x) * 4;
            hf[o + 0] = (__fp16)L; hf[o + 1] = (__fp16)L; hf[o + 2] = (__fp16)L; hf[o + 3] = (__fp16)1.0f;
        }
    }
    std::vector<float> hproxy;
    e.downsample_proxy_rgba16f(hsrc.data(), w * 8, hproxy, hdr.inv_white_scale, pool);
    std::vector<uint8_t> hoff0(hsrc.size()), hoff1(hsrc.size()), hleg(hsrc.size()), hnew(hsrc.size());
    e.compose_edit_rgba16f(edit, hproxy, hsrc.data(), w * 8, hoff0.data(), w * 8, 255.f, 1.35f, false, 0, 0, hdr, pool, 0, nullptr);
    e.compose_edit_rgba16f(edit, hproxy, hsrc.data(), w * 8, hoff1.data(), w * 8, 255.f, 1.35f, false, 0, 0, hdr, pool, 0, &pv_off);
    check(hoff0 == hoff1, "HDR HUD Guard Off must be byte-exact");
    e.compose_edit_rgba16f(edit, hproxy, hsrc.data(), w * 8, hleg.data(), w * 8, 255.f, 1.35f, false, 0, 0, hdr, pool, 0, &pv_leg);
    e.compose_edit_rgba16f(edit, hproxy, hsrc.data(), w * 8, hnew.data(), w * 8, 255.f, 1.35f, false, 0, 0, hdr, pool, 0, &pv_new);
    const __fp16* a0 = reinterpret_cast<const __fp16*>(hoff0.data());
    const __fp16* al = reinterpret_cast<const __fp16*>(hleg.data());
    const __fp16* an = reinterpret_cast<const __fp16*>(hnew.data());
    double ht_off = 0, ht_leg = 0, ht_new = 0, hc_off = 0, hc_leg = 0, hc_new = 0;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t o = (size_t(y) * w + x) * 4;
            const double s0 = double(hf[o]);
            if (text_mask[size_t(y) * w + x]) {
                ht_off += std::abs(double(a0[o]) - s0);
                ht_leg += std::abs(double(al[o]) - s0);
                ht_new += std::abs(double(an[o]) - s0);
            } else if (y < h / 2 - 40) {
                hc_off += std::abs(double(a0[o]) - s0);
                hc_leg += std::abs(double(al[o]) - s0);
                hc_new += std::abs(double(an[o]) - s0);
            }
        }
    }
    const double hdr_txt_kept = (1.0 - ht_new / ht_off) / (1.0 - ht_leg / ht_off);
    const double hdr_cld_rem_new = 1.0 - hc_new / hc_off;
    const double hdr_cld_rem_leg = 1.0 - hc_leg / hc_off;
    check(hdr_txt_kept >= 0.93, "HDR text-only HUD guard kept < 93% of legacy text protection over mid bg");
    check(hdr_cld_rem_leg > 0.50 && hdr_cld_rem_new <= 0.02, "HDR bright cloud removal did not drop <= 2%");

    // 3. HDR bright-cloud text (1.0x white letters over 0.70x bright cloud) keeps >= 90% legacy protection
    //    thanks to invCurve linear contrast, while a warm sunlit skin arm next to dark bg gets <= 1% false protection.
    {
        std::vector<uint8_t> hsrc2(size_t(w) * h * 8);
        __fp16* hf2 = reinterpret_cast<__fp16*>(hsrc2.data());
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                float r_m = 0.70f, g_m = 0.70f, b_m = 0.70f;
                if (y < h / 2) {
                    // Warm sunlit skin arm (x in [200, 320]) against dark room background (0.06)
                    if (x >= 200 && x < 320) {
                        r_m = 0.94f; g_m = 0.72f; b_m = 0.56f;
                    } else {
                        r_m = g_m = b_m = 0.06f;
                    }
                } else if (text_mask[size_t(y) * w + x]) {
                    r_m = g_m = b_m = 1.00f;
                }
                const size_t o = (size_t(y) * w + x) * 4;
                hf2[o + 0] = (__fp16)(r_m * hdr.sdr_white_scale);
                hf2[o + 1] = (__fp16)(g_m * hdr.sdr_white_scale);
                hf2[o + 2] = (__fp16)(b_m * hdr.sdr_white_scale);
                hf2[o + 3] = (__fp16)1.0f;
            }
        }
        std::vector<float> hproxy2;
        e.downsample_proxy_rgba16f(hsrc2.data(), w * 8, hproxy2, hdr.inv_white_scale, pool);
        std::vector<uint8_t> ho2(hsrc2.size()), hl2(hsrc2.size()), hn2(hsrc2.size());
        e.compose_edit_rgba16f(edit, hproxy2, hsrc2.data(), w * 8, ho2.data(), w * 8, 255.f, 1.35f, false, 0, 0, hdr, pool, 0, nullptr);
        e.compose_edit_rgba16f(edit, hproxy2, hsrc2.data(), w * 8, hl2.data(), w * 8, 255.f, 1.35f, false, 0, 0, hdr, pool, 0, &pv_leg);
        e.compose_edit_rgba16f(edit, hproxy2, hsrc2.data(), w * 8, hn2.data(), w * 8, 255.f, 1.35f, false, 0, 0, hdr, pool, 0, &pv_new);
        const __fp16* b0 = reinterpret_cast<const __fp16*>(ho2.data());
        const __fp16* bl = reinterpret_cast<const __fp16*>(hl2.data());
        const __fp16* bn = reinterpret_cast<const __fp16*>(hn2.data());
        double bt_off = 0, bt_leg = 0, bt_new = 0, arm_off = 0, arm_new = 0;
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const size_t o = (size_t(y) * w + x) * 4;
                const double s0 = double(hf2[o]);
                if (text_mask[size_t(y) * w + x]) {
                    bt_off += std::abs(double(b0[o]) - s0);
                    bt_leg += std::abs(double(bl[o]) - s0);
                    bt_new += std::abs(double(bn[o]) - s0);
                } else if (y >= 40 && y < h / 2 - 40 && x >= 200 && x < 320) {
                    arm_off += std::abs(double(b0[o]) - s0);
                    arm_new += std::abs(double(bn[o]) - s0);
                }
            }
        }
        const double hdr_bright_txt_kept = (1.0 - bt_new / bt_off) / (1.0 - bt_leg / bt_off);
        const double hdr_arm_false_rem = 1.0 - arm_new / arm_off;
        check(hdr_bright_txt_kept >= 0.90, "HDR text over 0.70x bright cloud kept < 90% of legacy text protection");
        check(hdr_arm_false_rem <= 0.01, "Warm sunlit skin arm next to dark bg had > 1% false HUD protection");
    }

    // 4. SDR warm sunlit skin arm next to dark background also keeps <= 1% interior false protection
    {
        std::vector<uint8_t> ssrc2(size_t(w) * h * 4, 255);
        for (int y = 0; y < h; ++y) {
            uint8_t* r = ssrc2.data() + size_t(y) * w * 4;
            for (int x = 0; x < w; ++x) {
                if (x >= 200 && x < 320) {
                    r[x * 4 + 0] = 158; r[x * 4 + 1] = 190; r[x * 4 + 2] = 248; // BGRA warm sunlit skin
                } else {
                    r[x * 4 + 0] = 16; r[x * 4 + 1] = 16; r[x * 4 + 2] = 16;
                }
                r[x * 4 + 3] = 255;
            }
        }
        std::vector<float> sproxy2;
        e.downsample_proxy(ssrc2.data(), w * 4, sproxy2, pool);
        std::vector<uint8_t> so2(ssrc2.size()), sn2(ssrc2.size());
        e.compose_edit(edit, sproxy2, ssrc2.data(), w * 4, so2.data(), w * 4, 255.f, 1.35f, false, 0, 0, pool, 0, nullptr);
        e.compose_edit(edit, sproxy2, ssrc2.data(), w * 4, sn2.data(), w * 4, 255.f, 1.35f, false, 0, 0, pool, 0, &pv_new);
        double arm_off = 0, arm_new = 0;
        for (int y = 40; y < h - 40; ++y) {
            for (int x = 200; x < 320; ++x) {
                const size_t o = (size_t(y) * w + x) * 4 + 2; // R channel
                arm_off += std::abs(int(so2[o]) - int(ssrc2[o]));
                arm_new += std::abs(int(sn2[o]) - int(ssrc2[o]));
            }
        }
        const double sdr_arm_false_rem = 1.0 - arm_new / arm_off;
        check(sdr_arm_false_rem <= 0.01, "SDR warm sunlit skin arm next to dark bg had > 1% false HUD protection");
    }

    // 5. Pure-white (R=G=B=255) vertical pillar/sleeve next to dark bg also keeps <= 3% false protection under 4-axis thin8
    {
        std::vector<uint8_t> wsrc(size_t(w) * h * 4, 255);
        for (int y = 0; y < h; ++y) {
            uint8_t* r = wsrc.data() + size_t(y) * w * 4;
            for (int x = 0; x < w; ++x) {
                const uint8_t v = (x >= 200 && x < 340) ? 255 : 16;
                r[x * 4 + 0] = r[x * 4 + 1] = r[x * 4 + 2] = v; r[x * 4 + 3] = 255;
            }
        }
        std::vector<float> wproxy;
        e.downsample_proxy(wsrc.data(), w * 4, wproxy, pool);
        std::vector<uint8_t> wo(wsrc.size()), wn(wsrc.size());
        e.compose_edit(edit, wproxy, wsrc.data(), w * 4, wo.data(), w * 4, 255.f, 1.35f, false, 0, 0, pool, 0, nullptr);
        e.compose_edit(edit, wproxy, wsrc.data(), w * 4, wn.data(), w * 4, 255.f, 1.35f, false, 0, 0, pool, 0, &pv_new);
        double w_off = 0, w_new = 0;
        for (int y = 40; y < h - 40; ++y) {
            for (int x = 200; x < 340; ++x) {
                const size_t o = (size_t(y) * w + x) * 4;
                w_off += std::abs(int(wo[o]) - int(wsrc[o]));
                w_new += std::abs(int(wn[o]) - int(wsrc[o]));
            }
        }
        const double white_edge_false_rem = 1.0 - w_new / w_off;
        check(white_edge_false_rem <= 0.03, "Pure-white pillar next to dark bg had > 3% false HUD protection");
    }
}

static void check_surface_lock_luminance_balance() {
    constexpr int w = 64, h = 32, gw = 16, gh = 8;
    Engine e(Engine::CompositorCanvasTag{}, gw, gh);
    e.configure(w, h);
    returnal_fast::ThreadPool pool(2);
    overlay_extras::OverlayPostView pv{};
    pv.surface_lock = 1; // Balanced
    std::vector<float> edit(size_t(gw) * gh * 3, 0.16f); // +40.8 levels before range gating

    auto run_case = [&](uint8_t base_v, float proxy_v) -> double {
        std::vector<uint8_t> src(size_t(w) * h * 4, 255), dst(size_t(w) * h * 4, 255);
        for (int i = 0; i < w * h; ++i) {
            src[i * 4 + 0] = src[i * 4 + 1] = src[i * 4 + 2] = base_v;
            src[i * 4 + 3] = 255;
        }
        std::vector<float> proxy(size_t(gw) * gh * 3, proxy_v);
        e.compose_edit(edit, proxy, src.data(), w * 4, dst.data(), w * 4,
                       255.f, 1.0f, true, 0, 0, pool, 0, &pv, true);
        double sum = 0.0;
        for (int y = 4; y < h - 4; ++y)
            for (int x = 8; x < w - 8; ++x)
                sum += double(int(dst[(y * w + x) * 4 + 0]) - int(base_v));
        return sum / double((h - 8) * (w - 16));
    };

    // 1. Dark band (<= 0.25): denom == 1.0 -> exact legacy range = 1 / (1 + 55 * 3 * 0.10^2) = 0.3774 -> conf = 0.3774 -> ~15.4 levels
    const double d_dark = run_case(48, 48.0f / 255.0f - 0.10f);
    check(std::fabs(d_dark - 15.4) <= 1.2, "Dark band <= 0.25 Surface Lock range changed unexpectedly");

    // 2. Bright band (0.6875 = 175/255) with same 0.10 per-channel texture delta:
    //    lden = 1 + 0.9*(0.6875-0.25) = 1.39375, lden^2 = 1.9425 -> range = 1.9425 / (1.9425 + 1.65) = 0.5407 -> ~22.1 levels (> d_dark + 5.0)
    const double d_bright = run_case(175, 175.0f / 255.0f - 0.10f);
    check(d_bright >= d_dark + 5.0 && std::fabs(d_bright - 22.1) <= 1.2,
          "Bright band Surface Lock did not soften texture attenuation as expected");

    // 3. True color mismatch in bright band (||Delta|| = 0.45 -> 0.26/ch): still strongly rejected (range <= 0.205 -> <= 9.5 levels)
    const double d_reject = run_case(200, 200.0f / 255.0f - 0.26f);
    check(d_reject <= 9.5, "Bright band Surface Lock failed to reject true color mismatch");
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
        anti_flicker_and_area_proxy_checks();
        async_640_pan_and_twoband_checks();
        check_pyramid_recycled_buffer_384();
        check_text_only_hud_guard();
        check_surface_lock_luminance_balance();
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
