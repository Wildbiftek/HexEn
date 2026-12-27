#pragma once

// Universal Multi-Resolution Hybrid + Pure-Hexagon Engine for Real 114.26M DLSS 5 preset-b Teacher.
//
// Supports BOTH:
//   - Pure-Hexagon mode (NRHYB002 is_pure=1, e.g. 384x224 field 384x256):
//       ALL 42 stages (b00..b30 + head) run 100% on Hexagon V81 (~16.9 ms, 0% CPU neural compute, 0% GPU!).
//       CPU only runs tiny lift (~0.3 ms) + ARM64 NEON compose (~0.7 ms) on 4 BELOW_NORMAL threads -> <3% CPU!
//   - Hybrid mode (NRHYB001 640x360, NRHYB002 512x288 / 384x224):
//       Low-priority Oryon NEON FP16 front/back (b00..02 / b28..30) overlapped concurrently with
//       Hexagon V81 b03..b27 core (5.25 ms @ 384x224, 8.32 ms @ 512x288, 12.86 ms @ 640x360).
//       Zero-judder fresh-frame compose applies the 1-frame-pipelined signed lighting edit directly
//       onto the current WGC frame (zero 20.7 MB copy, zero 1-frame pixel/camera lag!).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

#include "returnal_fast_pool.hpp"
#include "overlay_post_view.hpp"
#include "hdr_pipeline.hpp"
#include "local_motion.hpp"
#include "pan_recovery.hpp"
#include "foveated_nr.hpp"
#include "regional_motion.hpp"
#include "lift_quant.hpp"
#include "neural_history.hpp"

namespace universal_teacher {

struct PublishedEffect {
    std::vector<float> edit;
    std::vector<float> proxy;
    int out_gidx = 0;
    uint64_t source_seq = 0;
    uint64_t ready_seq = 0;
    double capture_ms = 0.0;
    double capture_lead_ms = -1.0;
    uint64_t debug_edit_fnv1a = 0;
    uint64_t debug_proxy_fnv1a = 0;
};

struct AsyncComposeOpts {
    bool enabled = false;
    bool ambient_only = false;
    float ambient_weight = 0.78f;
    const float* cur_proxy = nullptr;
    size_t cur_proxy_size = 0;
};

class UniversalTeacherEngine {
public:
#ifdef HEXEN_FIDELITY
    // Only the offline diagnostic executable has these taps.
    mutable std::vector<float> trace_alpha;
    mutable bool trace_history=false;
    void trace_previous(const std::vector<uint8_t>& proxy,const std::vector<uint8_t>& edit) {
        if (proxy.size()!=prev_proxy_.size()*sizeof(float) || edit.size()!=prev_edit_.size()*sizeof(float))
            throw std::runtime_error("History geometry mismatch");
        std::memcpy(prev_proxy_.data(),proxy.data(),proxy.size());
        std::memcpy(prev_edit_.data(),edit.data(),edit.size());
        prev_published_.reset();
        edit_hist_in_slot_ = false;
        proxy_hist_in_slot_ = false;
        has_prev_=true;
    }
#endif
    static constexpr float kPresetBBlendScale = 0.76708984375f; // block30.layer0.blend_scale from preset-b

    struct Slot {
        std::vector<float> proxy;        // grid_h * grid_w * 3 ([0, 1])
        std::vector<__fp16> adapter;     // field_h * field_w * 32 (hybrid only)
        std::vector<__fp16> skip0;       // (field_h/2) * (field_w/2) * 32 (hybrid only)
        std::vector<uint16_t> npu_in;    // core_h*core_w*64 (hybrid) or field_h*field_w*32 (pure)
        std::vector<uint16_t> npu_out;   // core_h*core_w*64 (hybrid) or field_h*field_w*4  (pure)
        std::vector<float> edit_grid;    // grid_h * grid_w * 3 (signed RGB edit in [-1, 1])
    };

    explicit UniversalTeacherEngine(const std::filesystem::path& model_dir)
        : UniversalTeacherEngine(model_dir / "cpu_front_back_weights.bin", true) {}

    // Unified inference has one producer per graph. Async composition reads a
    // PublishedEffect, and neural history owns its own previous-frame storage.
    struct UnifiedIO { bool registered_input, registered_output; };
    UniversalTeacherEngine(const std::filesystem::path& weights_file, bool /*direct_file*/,
                           std::optional<UnifiedIO> io = std::nullopt)
        : slots_(io ? 1 : 2) {
        load_weights(weights_file.string());
        noise_ = precompute_noise(field_h_, field_w_, 3108u);
        for (auto& s : slots_) {
            s.proxy.assign(size_t(grid_h_) * grid_w_ * 3, 0.0f);
            s.edit_grid.assign(size_t(grid_h_) * grid_w_ * 3, 0.0f);
            // Registration is per direction. A partially registered graph
            // still needs the ordinary client buffer for the other direction.
            if (!io || !io->registered_input) s.npu_in.assign(in_elems(), 0);
            if (!io || !io->registered_output) s.npu_out.assign(out_elems(), 0);
            if (!is_pure_) {
                s.adapter.resize(size_t(field_h_) * field_w_ * 32);
                s.skip0.resize(size_t(field_h_ / 2) * (field_w_ / 2) * 32);
            }
        }
        if (!is_pure_) {
            buf_half_a_.resize(size_t(field_h_ / 2) * (field_w_ / 2) * 32);
            buf_half_b_.resize(size_t(field_h_ / 2) * (field_w_ / 2) * 32);
            buf_y_.resize(size_t(field_h_) * field_w_ * 32);
            buf_q_.resize(size_t(field_h_) * field_w_ * 32);
            buf_k_.resize(size_t(field_h_) * field_w_ * 32);
            buf_v_.resize(size_t(field_h_) * field_w_ * 32);
        }
        prev_edit_.assign(size_t(grid_h_) * grid_w_ * 3, 0.0f);
        prev_proxy_.assign(size_t(grid_h_) * grid_w_ * 3, 0.0f);
    }

    // Lightweight compositor-only canvas (used by 3840x2160 4K Global-Anchored Overlapped-Tile Reference mode)
    struct CompositorCanvasTag {};
    UniversalTeacherEngine(CompositorCanvasTag, int grid_w, int grid_h) : slots_(1) {
        is_pure_ = true;
        grid_w_ = grid_w;
        grid_h_ = grid_h;
        field_w_ = grid_w;
        field_h_ = grid_h;
        core_w_ = 0;
        core_h_ = 0;
        slots_[0].proxy.assign(size_t(grid_h_) * size_t(grid_w_) * 3, 0.0f);
        slots_[0].edit_grid.assign(size_t(grid_h_) * size_t(grid_w_) * 3, 0.0f);
    }

    // Fast O(1)-per-pixel separable box blur (2-pass smooth low-pass filter) for 4K tile global-frequency anchoring
    static void box_blur_rgb_separable(const float* src, float* dst, std::vector<float>& tmp,
                                       int w, int h, int radius, returnal_fast::ThreadPool& pool) {
        const size_t total = size_t(w) * size_t(h) * 3;
        if (tmp.size() != total) tmp.resize(total);
        const int r = std::clamp(radius, 1, std::max(1, std::min(w, h) / 2));
        auto one_pass = [&](const float* in_ptr, float* out_ptr) {
            // Horizontal pass: in_ptr -> tmp
            pool.parallel_for([&](int band, int bands) {
                const int y0 = (h * band) / bands;
                const int y1 = (h * (band + 1)) / bands;
                const float inv_k = 1.0f / float(2 * r + 1);
                for (int y = y0; y < y1; ++y) {
                    const float* sr = in_ptr + size_t(y) * size_t(w) * 3;
                    float* tr = tmp.data() + size_t(y) * size_t(w) * 3;
                    double acc0 = 0.0, acc1 = 0.0, acc2 = 0.0;
                    for (int k = -r; k <= r; ++k) {
                        const int cx = std::clamp(k, 0, w - 1);
                        acc0 += sr[cx * 3 + 0];
                        acc1 += sr[cx * 3 + 1];
                        acc2 += sr[cx * 3 + 2];
                    }
                    tr[0] = float(acc0 * inv_k);
                    tr[1] = float(acc1 * inv_k);
                    tr[2] = float(acc2 * inv_k);
                    for (int x = 1; x < w; ++x) {
                        const int x_add = std::min(w - 1, x + r);
                        const int x_sub = std::max(0, x - r - 1);
                        acc0 += double(sr[x_add * 3 + 0]) - double(sr[x_sub * 3 + 0]);
                        acc1 += double(sr[x_add * 3 + 1]) - double(sr[x_sub * 3 + 1]);
                        acc2 += double(sr[x_add * 3 + 2]) - double(sr[x_sub * 3 + 2]);
                        tr[x * 3 + 0] = float(acc0 * inv_k);
                        tr[x * 3 + 1] = float(acc1 * inv_k);
                        tr[x * 3 + 2] = float(acc2 * inv_k);
                    }
                }
            });
            // Vertical pass: tmp -> out_ptr (striped over columns for cache-friendly streaming)
            pool.parallel_for([&](int band, int bands) {
                const int x0 = (w * band) / bands;
                const int x1 = (w * (band + 1)) / bands;
                const float inv_k = 1.0f / float(2 * r + 1);
                const size_t stride = size_t(w) * 3;
                std::vector<double> acc(size_t(x1 - x0) * 3, 0.0);
                for (int k = -r; k <= r; ++k) {
                    const int cy = std::clamp(k, 0, h - 1);
                    const float* row = tmp.data() + size_t(cy) * stride + size_t(x0) * 3;
                    for (int i = 0; i < (x1 - x0) * 3; ++i) acc[size_t(i)] += row[i];
                }
                {
                    float* dst0 = out_ptr + size_t(x0) * 3;
                    for (int i = 0; i < (x1 - x0) * 3; ++i) dst0[i] = float(acc[size_t(i)] * inv_k);
                }
                for (int y = 1; y < h; ++y) {
                    const int y_add = std::min(h - 1, y + r);
                    const int y_sub = std::max(0, y - r - 1);
                    const float* r_add = tmp.data() + size_t(y_add) * stride + size_t(x0) * 3;
                    const float* r_sub = tmp.data() + size_t(y_sub) * stride + size_t(x0) * 3;
                    float* r_out = out_ptr + size_t(y) * stride + size_t(x0) * 3;
                    for (int i = 0; i < (x1 - x0) * 3; ++i) {
                        acc[size_t(i)] += double(r_add[i]) - double(r_sub[i]);
                        r_out[i] = float(acc[size_t(i)] * inv_k);
                    }
                }
            });
        };
        one_pass(src, dst);
        one_pass(dst, dst);
    }

    // Active-rectangle bilinear resample between arbitrary RGB float grids (matches bridge_map_coord geometry)
    static void resample_rgb_active_rect(const float* src, int w1, int h1, int off1_x, int off1_y, int fit1_w, int fit1_h,
                                         float* dst, int w2, int h2, int off2_x, int off2_y, int fit2_w, int fit2_h,
                                         returnal_fast::ThreadPool& pool) {
        std::vector<int> x0_3(static_cast<size_t>(w2)), x1_3(static_cast<size_t>(w2));
        std::vector<float> wx(static_cast<size_t>(w2)), wx0(static_cast<size_t>(w2));
        for (int c = 0; c < w2; ++c) {
            const float fx = bridge_map_coord(c, w2, off2_x, fit2_w, w1, off1_x, fit1_w, false);
            const int x0 = int(std::floor(fx));
            const int x1 = std::min(w1 - 1, x0 + 1);
            x0_3[size_t(c)] = x0 * 3;
            x1_3[size_t(c)] = x1 * 3;
            wx[size_t(c)] = fx - float(x0);
            wx0[size_t(c)] = 1.0f - wx[size_t(c)];
        }
        std::vector<int> y0_a(static_cast<size_t>(h2)), y1_a(static_cast<size_t>(h2));
        std::vector<float> wy_a(static_cast<size_t>(h2)), wy0_a(static_cast<size_t>(h2));
        for (int r = 0; r < h2; ++r) {
            const float fy = bridge_map_coord(r, h2, off2_y, fit2_h, h1, off1_y, fit1_h, false);
            const int y0 = int(std::floor(fy));
            const int y1 = std::min(h1 - 1, y0 + 1);
            y0_a[size_t(r)] = y0;
            y1_a[size_t(r)] = y1;
            wy_a[size_t(r)] = fy - float(y0);
            wy0_a[size_t(r)] = 1.0f - wy_a[size_t(r)];
        }
        pool.parallel_for([&](int band, int bands) {
            const int r0 = (h2 * band) / bands;
            const int r1 = (h2 * (band + 1)) / bands;
            for (int r = r0; r < r1; ++r) {
                const float* sr0 = src + size_t(y0_a[size_t(r)]) * size_t(w1) * 3;
                const float* sr1 = src + size_t(y1_a[size_t(r)]) * size_t(w1) * 3;
                float* dr = dst + size_t(r) * size_t(w2) * 3;
                const float wy = wy_a[size_t(r)], wy0 = wy0_a[size_t(r)];
                for (int c = 0; c < w2; ++c) {
                    const int o0 = x0_3[size_t(c)], o1 = x1_3[size_t(c)];
                    const float w00 = wy0 * wx0[size_t(c)], w01 = wy0 * wx[size_t(c)];
                    const float w10 = wy  * wx0[size_t(c)], w11 = wy  * wx[size_t(c)];
                    dr[c * 3 + 0] = sr0[o0 + 0] * w00 + sr0[o1 + 0] * w01 + sr1[o0 + 0] * w10 + sr1[o1 + 0] * w11;
                    dr[c * 3 + 1] = sr0[o0 + 1] * w00 + sr0[o1 + 1] * w01 + sr1[o0 + 1] * w10 + sr1[o1 + 1] * w11;
                    dr[c * 3 + 2] = sr0[o0 + 2] * w00 + sr0[o1 + 2] * w01 + sr1[o0 + 2] * w10 + sr1[o1 + 2] * w11;
                }
            }
        });
    }

    bool is_pure() const { return is_pure_; }
    int grid_w() const { return grid_w_; }
    int grid_h() const { return grid_h_; }
    int fit_w() const { return fit_w_; }
    int fit_h() const { return fit_h_; }
    int off_x() const { return off_x_; }
    int off_y() const { return off_y_; }
    size_t in_elems() const { return is_pure_ ? size_t(field_h_) * field_w_ * 32 : size_t(core_h_) * core_w_ * 64; }
    size_t out_elems() const { return is_pure_ ? size_t(field_h_) * field_w_ * 4 : size_t(core_h_) * core_w_ * 64; }

    Slot& slot(int idx) { return slots_.at(idx & 1); }
    const Slot& slot(int idx) const { return slots_.at(idx & 1); }

    void set_temporal_reprojection(bool v) { temporal_reprojection_ = v; }
    void set_temporal_sigmoid_skip(bool v) { temporal_sigmoid_skip_ = v; }
    bool temporal_sigmoid_skip() const { return temporal_sigmoid_skip_; }
    void set_fast_host_pipeline(bool v) { fast_host_pipeline_ = v; }
    bool fast_host_pipeline() const { return fast_host_pipeline_; }
    void set_fast_npu_lift(bool v) { fast_npu_lift_ = v; }
    bool fast_npu_lift() const { return fast_npu_lift_; }
    void set_area_proxy(bool v) { area_proxy_ = v; }
    bool area_proxy() const { return area_proxy_; }
    void set_anti_flicker_temporal(bool v) { anti_flicker_temporal_ = v; }
    bool anti_flicker_temporal() const { return anti_flicker_temporal_; }
    void set_white_point_scale(float w) { white_point_scale_ = std::clamp(w, 0.70f, 1.50f); }
    void set_white_point_active(bool active) { white_point_active_ = active; }
    void set_white_point_boost(float g) { white_point_boost_ = std::max(1.0f, std::isfinite(g) ? g : 1.0f); }
    void set_white_point_knee(float k) { white_point_knee_ = std::clamp(std::isfinite(k) ? k : 0.80f, 0.50f, 0.99f); }
    void set_legacy_bright(bool v) { legacy_bright_ = v; }
    float white_point_scale() const { return white_point_scale_; }
    bool white_point_active() const { return white_point_active_; }
    float white_point_boost() const { return white_point_boost_; }
    int white_point_boost_milli() const { return int(std::lround(white_point_boost_ * 1000.0f)); }
    float white_point_knee() const { return white_point_knee_; }
    bool legacy_bright() const { return legacy_bright_; }
    int white_point_milli() const { return int(std::lround(white_point_scale_ * 1000.0f)); }
    bool has_custom_white_point() const { return std::fabs(white_point_scale_ - 1.0f) >= 1e-4f; }
    bool uses_white_point_decode() const {
        return legacy_bright_ ? has_custom_white_point() : (white_point_active_ || has_custom_white_point());
    }
    void set_nr_conditioning(float style, float tone, float structure) {
        nr_style_ = std::clamp(style, -0.08f, 0.08f);
        nr_tone_ = std::clamp(tone, 0.50f, 1.35f);
        nr_structure_ = std::clamp(structure, 0.50f, 1.35f);
    }
    bool has_custom_conditioning() const {
        return std::fabs(nr_style_) >= 1e-4f || std::fabs(nr_tone_ - 1.0f) >= 1e-4f ||
               std::fabs(nr_structure_ - 1.0f) >= 1e-4f;
    }
    void reset_sigmoid_skip_stats() const {
        sig_skip_eligible_groups_.store(0, std::memory_order_relaxed);
        sig_skip_total_groups_.store(0, std::memory_order_relaxed);
    }
    uint64_t sigmoid_skip_eligible_groups() const { return sig_skip_eligible_groups_.load(std::memory_order_relaxed); }
    uint64_t sigmoid_skip_total_groups() const { return sig_skip_total_groups_.load(std::memory_order_relaxed); }

    bool has_prev() const { return has_prev_; }
    const std::shared_ptr<const PublishedEffect>& prev_published() const { return prev_published_; }
    float out_scale() const { return W_.out_scale; }
    int32_t out_zp() const { return W_.out_zp; }
    int field_w() const { return field_w_; }
    int field_h() const { return field_h_; }
    const __fp16* lift_weights_f16() const { return W_.lift; }
    const __fp16* noise_f16() const { return noise_.data(); }
    float in_scale() const { return W_.in_scale; }
    int32_t in_zp() const { return W_.in_zp; }
    float nr_style() const { return nr_style_; }
    float nr_tone() const { return nr_tone_; }
    float nr_structure() const { return nr_structure_; }

    void reset_temporal() {
        has_prev_ = false;
        edit_hist_in_slot_ = false;
        proxy_hist_in_slot_ = false;
        prev_published_.reset();
    }

    void promote_slot_edit_to_history(Slot& S) {
        if (edit_hist_in_slot_ && slots_.size() == 1 && &S == &slots_[0] &&
            S.edit_grid.size() == prev_edit_.size()) {
            prev_edit_.swap(S.edit_grid);
            edit_hist_in_slot_ = false;
        }
    }

    void promote_slot_proxy_to_history(Slot& S) {
        if (proxy_hist_in_slot_ && slots_.size() == 1 && &S == &slots_[0] &&
            S.proxy.size() == prev_proxy_.size()) {
            prev_proxy_.swap(S.proxy);
            proxy_hist_in_slot_ = false;
        }
    }

    void materialize_slot_proxy_history(const Slot& S) {
        if (proxy_hist_in_slot_ && slots_.size() == 1 && &S == &slots_[0] &&
            S.proxy.size() == prev_proxy_.size()) {
            std::memcpy(prev_proxy_.data(), S.proxy.data(), S.proxy.size() * sizeof(float));
            proxy_hist_in_slot_ = false;
        }
    }

    void commit_published_history(std::shared_ptr<const PublishedEffect> eff, float temporal_strength) {
        if (temporal_strength > 0.001f || !has_prev_) {
            prev_published_ = std::move(eff);
            edit_hist_in_slot_ = false;
            proxy_hist_in_slot_ = false;
            has_prev_ = true;
        }
    }

    // Direct decoder entry for exact boundary & mixed-lane unit verification
    void debug_decode_pure_u16_neon(const uint16_t* src_npu_u16,
                                    const float* add_proxy_ptr,
                                    const float* base_proxy_ptr,
                                    const float* prev_proxy_ptr,
                                    const float* prev_edit_ptr,
                                    float* dst_edit_ptr,
                                    bool use_temp,
                                    float max_alpha,
                                    returnal_fast::ThreadPool& pool) const {
        decode_pure_u16_neon(src_npu_u16, add_proxy_ptr, base_proxy_ptr,
                             prev_proxy_ptr, prev_edit_ptr, dst_edit_ptr,
                             use_temp, max_alpha, pool);
    }

    void debug_apply_anti_flicker_temporal(const float* cur_proxy, const float* prev_proxy,
                                           const float* prev_edit, float* dst_edit,
                                           float dx_f, float dy_f, float max_alpha,
                                           returnal_fast::ThreadPool& pool,
                                           __fp16* dst_fp16_rgba = nullptr) const {
        apply_anti_flicker_temporal_neon(cur_proxy, prev_proxy, prev_edit, dst_edit,
                                         dx_f, dy_f, max_alpha, pool, dst_fp16_rgba);
    }

    void configure(int src_w, int src_h) {
        if (src_w == src_w_ && src_h == src_h_) return;
        configure_layout(src_w,src_h,nullptr);
    }

    // Only the display worker changes the mapping, with the async producer fenced.
    bool is_foveated() const { return foveated_grid_; }
    void configure_layout(int src_w, int src_h, const foveated::Layout* mapping) {
        foveated_grid_ = mapping != nullptr;
        if (mapping) foveated_layout_ = *mapping;
        bridge_cache_.w1 = 0; // Density and offsets can change without a resize.
        src_w_ = src_w;
        src_h_ = src_h;
        has_prev_ = false;
        edit_hist_in_slot_ = false;
        proxy_hist_in_slot_ = false;
        prev_published_.reset();

        const double sx = double(src_w) * double(grid_h_) / double(src_h);
        const double sy = double(src_h) * double(grid_w_) / double(src_w);
        fit_w_ = std::clamp(int(std::lround(std::min(double(grid_w_), sx))), 16, grid_w_);
        fit_h_ = std::clamp(int(std::lround(std::min(double(grid_h_), sy))), 16, grid_h_);
        if (mapping) {
            fit_w_=mapping->x.work;
            fit_h_=mapping->y.work;
        }
        off_x_ = (grid_w_ - fit_w_) / 2;
        off_y_ = (grid_h_ - fit_h_) / 2;

        pack_x0_.resize(fit_w_); pack_x1_.resize(fit_w_);
        pack_y0_.resize(fit_h_); pack_y1_.resize(fit_h_);
        for (int cx = 0; cx < fit_w_; ++cx) {
            pack_x0_[cx] = std::clamp(int((double(cx) + 0.25) * double(src_w) / double(fit_w_)), 0, src_w - 1);
            pack_x1_[cx] = std::clamp(int((double(cx) + 0.75) * double(src_w) / double(fit_w_)), 0, src_w - 1);
        }
        for (int cy = 0; cy < fit_h_; ++cy) {
            pack_y0_[cy] = std::clamp(int((double(cy) + 0.25) * double(src_h) / double(fit_h_)), 0, src_h - 1);
            pack_y1_[cy] = std::clamp(int((double(cy) + 0.75) * double(src_h) / double(fit_h_)), 0, src_h - 1);
        }

        init_axis(grid_h_, src_h, float(off_y_), float(fit_h_), ynat_lo_, ynat_hi_, ynat_frac_);
        init_axis(grid_w_, src_w, float(off_x_), float(fit_w_), xnat_lo_, xnat_hi_, xnat_frac_);

        if (mapping) {
            mapping->x.tables(src_w,off_x_,grid_w_,pack_x0_,pack_x1_,xnat_lo_,xnat_hi_,xnat_frac_);
            mapping->y.tables(src_h,off_y_,grid_h_,pack_y0_,pack_y1_,ynat_lo_,ynat_hi_,ynat_frac_);
        }
        gx_off0_.resize(grid_w_);
        gx_off1_.resize(grid_w_);
        for (int x = 0; x < grid_w_; ++x) {
            const int fx = std::clamp(x - off_x_, 0, fit_w_ - 1);
            gx_off0_[x] = pack_x0_[fx] * 4;
            gx_off1_[x] = pack_x1_[fx] * 4;
        }
        gy_y0_.resize(grid_h_);
        gy_y1_.resize(grid_h_);
        for (int y = 0; y < grid_h_; ++y) {
            const int fy = std::clamp(y - off_y_, 0, fit_h_ - 1);
            gy_y0_[y] = pack_y0_[fy];
            gy_y1_[y] = pack_y1_[fy];
        }
        // Precompute 4x4 stratified box-filter tables (16 taps/cell) for anti-aliased CPU proxy.
        // Skip 4x4 when grid cells are already <= 2.5 px wide/tall (2x2 already covers the cell).
        use_area_4x4_ = (mapping != nullptr) ||
                        (double(src_w) / double(fit_w_) > 2.5) ||
                        (double(src_h) / double(fit_h_) > 2.5);
        static constexpr double kBoxFrac[4] = {0.125, 0.375, 0.625, 0.875};
        for (int k = 0; k < 4; ++k) {
            gx_box_[k].resize(grid_w_);
            gy_box_[k].resize(grid_h_);
            for (int x = 0; x < grid_w_; ++x) {
                const int fx = std::clamp(x - off_x_, 0, fit_w_ - 1);
                const double sx_src = mapping
                    ? (mapping->x.transform(double(fx) + kBoxFrac[k], true) * double(src_w) / double(mapping->x.reference))
                    : ((double(fx) + kBoxFrac[k]) * double(src_w) / double(fit_w_));
                gx_box_[k][x] = std::clamp(int(sx_src), 0, src_w - 1) * 4;
            }
            for (int y = 0; y < grid_h_; ++y) {
                const int fy = std::clamp(y - off_y_, 0, fit_h_ - 1);
                const double sy_src = mapping
                    ? (mapping->y.transform(double(fy) + kBoxFrac[k], true) * double(src_h) / double(mapping->y.reference))
                    : ((double(fy) + kBoxFrac[k]) * double(src_h) / double(fit_h_));
                gy_box_[k][y] = std::clamp(int(sy_src), 0, src_h - 1);
            }
        }
        const int pad_w = (src_w + 7) & ~7;
        xnat_frac0_.resize(size_t(src_w));
        xnat_frac_h_.assign(size_t(pad_w), (__fp16)0.0f);
        xnat_frac0_h_.assign(size_t(pad_w), (__fp16)1.0f);
        for (int x = 0; x < src_w; ++x) {
            xnat_frac0_[x] = 1.0f - xnat_frac_[x];
            xnat_frac_h_[x] = (__fp16)xnat_frac_[x];
            xnat_frac0_h_[x] = (__fp16)xnat_frac0_[x];
        }
    }

    // Standard single-slot API (for multi-pass / self-test / pure-Hexagon):
    void pack_bgra_any(const uint8_t* src_bgra, int w, int h, int pitch,
                       uint16_t* out_npu_u16, returnal_fast::ThreadPool& pool) {
        run_front_into(slots_[0], src_bgra, w, h, pitch, out_npu_u16, pool);
    }

    void decode_and_stabilize(const uint16_t* npu_out_u16, float temporal_strength,
                              returnal_fast::ThreadPool& pool) {
        run_back_from(slots_[0], npu_out_u16, temporal_strength, pool);
    }

    void compose_fast(const uint8_t* src_bgra, int src_pitch, uint8_t* dst_bgra, int dst_pitch,
                      float strength_scale, float boost, returnal_fast::ThreadPool& pool, int split_x = 0,
                      const overlay_extras::OverlayPostView* post_view = nullptr) const {
        compose_slot(slots_[0], src_bgra, src_pitch, dst_bgra, dst_pitch, strength_scale, boost, false, pool, split_x, post_view);
    }

    void compose_native_full(const uint8_t* src_bgra, int src_pitch, uint8_t* dst_bgra, int dst_pitch,
                             float strength_scale, float boost, returnal_fast::ThreadPool& pool, int split_x = 0,
                             const overlay_extras::OverlayPostView* post_view = nullptr) const {
        compose_slot(slots_[0], src_bgra, src_pitch, dst_bgra, dst_pitch, strength_scale, boost, true, pool, split_x, post_view);
    }

    // Thread-safe split helpers for decoupled Async Hexagon Producer || Native-FPS Display Consumer:
    // 1. Display thread downsamples fresh WGC BGRA8 -> dst_proxy [grid_h*grid_w*3] (~0.15 ms NEON)
    void downsample_proxy_band(const uint8_t* src_bgra, int src_pitch,
                               float* dst_proxy, int band, int bands) const {
        if (area_proxy_ && use_area_4x4_ && int(gx_box_[0].size()) == grid_w_ && int(gy_box_[0].size()) == grid_h_) {
            const int y0 = (grid_h_ * band) / bands;
            const int y1 = (grid_h_ * (band + 1)) / bands;
            constexpr float inv16_255 = 1.0f / (16.0f * 255.0f);
            const float32x4_t v_scale = vdupq_n_f32(inv16_255);
            const int* xb0 = gx_box_[0].data();
            const int* xb1 = gx_box_[1].data();
            const int* xb2 = gx_box_[2].data();
            const int* xb3 = gx_box_[3].data();
            auto gather4 = [](const uint8_t* rr, const int* xb) -> uint8x16_t {
                uint32x4_t v = vdupq_n_u32(0);
                v = vld1q_lane_u32(reinterpret_cast<const uint32_t*>(rr + xb[0]), v, 0);
                v = vld1q_lane_u32(reinterpret_cast<const uint32_t*>(rr + xb[1]), v, 1);
                v = vld1q_lane_u32(reinterpret_cast<const uint32_t*>(rr + xb[2]), v, 2);
                v = vld1q_lane_u32(reinterpret_cast<const uint32_t*>(rr + xb[3]), v, 3);
                return vreinterpretq_u8_u32(v);
            };
            for (int y = y0; y < y1; ++y) {
                const uint8_t* rows[4] = {
                    src_bgra + size_t(gy_box_[0][y]) * src_pitch,
                    src_bgra + size_t(gy_box_[1][y]) * src_pitch,
                    src_bgra + size_t(gy_box_[2][y]) * src_pitch,
                    src_bgra + size_t(gy_box_[3][y]) * src_pitch,
                };
                float* dst = dst_proxy + size_t(y) * grid_w_ * 3;
                int x = 0;
                for (; x + 4 <= grid_w_; x += 4) {
                    uint16x8_t lo = vdupq_n_u16(0), hi = vdupq_n_u16(0);
                    for (int ry = 0; ry < 4; ++ry) {
                        const uint8_t* rr = rows[ry];
                        const uint8x16_t v0 = gather4(rr, xb0 + x);
                        const uint8x16_t v1 = gather4(rr, xb1 + x);
                        const uint8x16_t v2 = gather4(rr, xb2 + x);
                        const uint8x16_t v3 = gather4(rr, xb3 + x);
                        lo = vaddq_u16(lo, vaddq_u16(vaddl_u8(vget_low_u8(v0), vget_low_u8(v1)),
                                                     vaddl_u8(vget_low_u8(v2), vget_low_u8(v3))));
                        hi = vaddq_u16(hi, vaddq_u16(vaddl_u8(vget_high_u8(v0), vget_high_u8(v1)),
                                                     vaddl_u8(vget_high_u8(v2), vget_high_u8(v3))));
                    }
                    const uint16x8_t br = vuzp1q_u16(lo, hi);
                    const uint16x8_t ga = vuzp2q_u16(lo, hi);
                    const uint16x8_t bg = vuzp1q_u16(br, ga);
                    const uint16x8_t ra = vuzp2q_u16(br, ga);
                    float32x4x3_t rgb_f = {{
                        vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(ra))), v_scale),
                        vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_high_u16(bg))), v_scale),
                        vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(bg))), v_scale),
                    }};
                    vst3q_f32(dst + x * 3, rgb_f);
                }
                for (; x < grid_w_; ++x) {
                    unsigned r = 0, g = 0, b = 0;
                    const int ox[4] = {xb0[x], xb1[x], xb2[x], xb3[x]};
                    for (int ry = 0; ry < 4; ++ry) {
                        const uint8_t* rr = rows[ry];
                        for (int rx = 0; rx < 4; ++rx) {
                            const int o = ox[rx];
                            b += rr[o + 0]; g += rr[o + 1]; r += rr[o + 2];
                        }
                    }
                    dst[x * 3 + 0] = float(r) * inv16_255;
                    dst[x * 3 + 1] = float(g) * inv16_255;
                    dst[x * 3 + 2] = float(b) * inv16_255;
                }
            }
            return;
        }
        const int* x0_arr = gx_off0_.data();
        const int* x1_arr = gx_off1_.data();
        const int* y0_arr = gy_y0_.data();
        const int* y1_arr = gy_y1_.data();
        const int y0 = (grid_h_ * band) / bands;
        const int y1 = (grid_h_ * (band + 1)) / bands;
        constexpr float inv4_255 = 1.0f / (4.0f * 255.0f);
        const float32x4_t v_scale = vdupq_n_f32(inv4_255);
        const bool use_fast = fast_host_pipeline_;
        for (int y = y0; y < y1; ++y) {
            const uint8_t* r0 = src_bgra + size_t(y0_arr[y]) * src_pitch;
            const uint8_t* r1 = src_bgra + size_t(y1_arr[y]) * src_pitch;
            float* dst = dst_proxy + size_t(y) * grid_w_ * 3;
            int x = 0;
            if (use_fast) {
                for (; x + 4 <= grid_w_; x += 4) {
                    uint32_t t00[4], t01[4], t10[4], t11[4];
                    for (int k = 0; k < 4; ++k) {
                        const int o0 = x0_arr[x + k], o1 = x1_arr[x + k];
                        std::memcpy(&t00[k], r0 + o0, 4);
                        std::memcpy(&t01[k], r0 + o1, 4);
                        std::memcpy(&t10[k], r1 + o0, 4);
                        std::memcpy(&t11[k], r1 + o1, 4);
                    }
                    const uint8x16_t v00 = vreinterpretq_u8_u32(vld1q_u32(t00));
                    const uint8x16_t v01 = vreinterpretq_u8_u32(vld1q_u32(t01));
                    const uint8x16_t v10 = vreinterpretq_u8_u32(vld1q_u32(t10));
                    const uint8x16_t v11 = vreinterpretq_u8_u32(vld1q_u32(t11));
                    const uint16x8_t lo = vaddq_u16(vaddl_u8(vget_low_u8(v00), vget_low_u8(v01)),
                                                    vaddl_u8(vget_low_u8(v10), vget_low_u8(v11)));
                    const uint16x8_t hi = vaddq_u16(vaddl_u8(vget_high_u8(v00), vget_high_u8(v01)),
                                                    vaddl_u8(vget_high_u8(v10), vget_high_u8(v11)));
                    // Register-only NEON de-interleave (zero stack spill, bit-exact sums):
                    // lo=[B0,G0,R0,A0, B1,G1,R1,A1], hi=[B2,G2,R2,A2, B3,G3,R3,A3]
                    const uint16x8_t br = vuzp1q_u16(lo, hi);      // [B0,R0,B1,R1, B2,R2,B3,R3]
                    const uint16x8_t ga = vuzp2q_u16(lo, hi);      // [G0,A0,G1,A1, G2,A2,G3,A3]
                    const uint16x8_t bg = vuzp1q_u16(br, ga);      // [B0,B1,B2,B3, G0,G1,G2,G3]
                    const uint16x8_t ra = vuzp2q_u16(br, ga);      // [R0,R1,R2,R3, A0,A1,A2,A3]
                    float32x4x3_t rgb_f = {{
                        vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(ra))), v_scale),
                        vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_high_u16(bg))), v_scale),
                        vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(bg))), v_scale),
                    }};
                    vst3q_f32(dst + x * 3, rgb_f);
                }
            } else {
                for (; x + 4 <= grid_w_; x += 4) {
                    uint32_t t00[4], t01[4], t10[4], t11[4];
                    for (int k = 0; k < 4; ++k) {
                        const int o0 = x0_arr[x + k], o1 = x1_arr[x + k];
                        std::memcpy(&t00[k], r0 + o0, 4);
                        std::memcpy(&t01[k], r0 + o1, 4);
                        std::memcpy(&t10[k], r1 + o0, 4);
                        std::memcpy(&t11[k], r1 + o1, 4);
                    }
                    uint8x16_t v00 = vreinterpretq_u8_u32(vld1q_u32(t00));
                    uint8x16_t v01 = vreinterpretq_u8_u32(vld1q_u32(t01));
                    uint8x16_t v10 = vreinterpretq_u8_u32(vld1q_u32(t10));
                    uint8x16_t v11 = vreinterpretq_u8_u32(vld1q_u32(t11));
                    uint16x8_t lo = vaddq_u16(vaddl_u8(vget_low_u8(v00), vget_low_u8(v01)),
                                              vaddl_u8(vget_low_u8(v10), vget_low_u8(v11)));
                    uint16x8_t hi = vaddq_u16(vaddl_u8(vget_high_u8(v00), vget_high_u8(v01)),
                                              vaddl_u8(vget_high_u8(v10), vget_high_u8(v11)));
                    uint16_t s16[16];
                    vst1q_u16(s16 + 0, lo);
                    vst1q_u16(s16 + 8, hi);
                    const uint32_t rv[4] = {s16[2], s16[6], s16[10], s16[14]};
                    const uint32_t gv[4] = {s16[1], s16[5], s16[9],  s16[13]};
                    const uint32_t bv[4] = {s16[0], s16[4], s16[8],  s16[12]};
                    float32x4x3_t rgb_f = {{
                        vmulq_f32(vcvtq_f32_u32(vld1q_u32(rv)), v_scale),
                        vmulq_f32(vcvtq_f32_u32(vld1q_u32(gv)), v_scale),
                        vmulq_f32(vcvtq_f32_u32(vld1q_u32(bv)), v_scale),
                    }};
                    vst3q_f32(dst + x * 3, rgb_f);
                }
            }
            for (; x < grid_w_; ++x) {
                const int x0 = x0_arr[x], x1 = x1_arr[x];
                const unsigned r = unsigned(r0[x0 + 2]) + r0[x1 + 2] + r1[x0 + 2] + r1[x1 + 2];
                const unsigned g = unsigned(r0[x0 + 1]) + r0[x1 + 1] + r1[x0 + 1] + r1[x1 + 1];
                const unsigned b = unsigned(r0[x0 + 0]) + r0[x1 + 0] + r1[x0 + 0] + r1[x1 + 0];
                dst[x * 3 + 0] = float(r) * inv4_255;
                dst[x * 3 + 1] = float(g) * inv4_255;
                dst[x * 3 + 2] = float(b) * inv4_255;
            }
        }
    }

    void downsample_proxy(const uint8_t* src_bgra, int src_pitch,
                          std::vector<float>& dst_proxy, returnal_fast::ThreadPool& pool) const {
        if (dst_proxy.size() != size_t(grid_h_) * grid_w_ * 3) {
            dst_proxy.resize(size_t(grid_h_) * grid_w_ * 3);
        }
        pool.parallel_for([&](int band, int bands) {
            downsample_proxy_band(src_bgra, src_pitch, dst_proxy.data(), band, bands);
        });
    }

    // Fused single-dispatch dual-grid downsample for mixed-res 2x presets (cuts ThreadPool barrier wakes in half
    // and keeps each vertical slice of src_bgra hot in L2/L3 cache across both grids!).
    void downsample_proxy_pair(const uint8_t* src_bgra, int src_pitch,
                               std::vector<float>& dst_p1,
                               const UniversalTeacherEngine& e2,
                               std::vector<float>& dst_p2,
                               returnal_fast::ThreadPool& pool) const {
        const size_t n1 = size_t(grid_h_) * grid_w_ * 3;
        const size_t n2 = size_t(e2.grid_h_) * e2.grid_w_ * 3;
        if (dst_p1.size() != n1) dst_p1.resize(n1);
        if (dst_p2.size() != n2) dst_p2.resize(n2);
        pool.parallel_for([&](int band, int bands) {
            downsample_proxy_band(src_bgra, src_pitch, dst_p1.data(), band, bands);
            e2.downsample_proxy_band(src_bgra, src_pitch, dst_p2.data(), band, bands);
        });
    }

    // 16-bit scRGB FP16 (RGBA16F) perceptual proxy downsampler for HDR capture.
    // Averages 4 linear scRGB samples per grid cell, then compresses via soft-knee perceptual transfer
    // so DLSS 5 ViT/Swin and JBU see clean [0, 1] RGB with preserved HDR highlight gradients.
    void downsample_proxy_band_rgba16f(const uint8_t* src_f16, int src_pitch,
                                       float* dst_proxy, float inv_white_scale,
                                       int band, int bands) const {
        if (area_proxy_ && use_area_4x4_ && int(gx_box_[0].size()) == grid_w_ && int(gy_box_[0].size()) == grid_h_) {
            const int y0 = (grid_h_ * band) / bands;
            const int y1 = (grid_h_ * (band + 1)) / bands;
            const float iw = std::max(1e-4f, inv_white_scale);
            const float16x4_t v_q0625 = vdup_n_f16((__fp16)0.0625f);
            const float16x8_t v_iw = vdupq_n_f16((__fp16)iw);
            const int* xb0 = gx_box_[0].data();
            const int* xb1 = gx_box_[1].data();
            const int* xb2 = gx_box_[2].data();
            const int* xb3 = gx_box_[3].data();
            for (int y = y0; y < y1; ++y) {
                const __fp16* rows[4] = {
                    reinterpret_cast<const __fp16*>(src_f16 + size_t(gy_box_[0][y]) * size_t(src_pitch)),
                    reinterpret_cast<const __fp16*>(src_f16 + size_t(gy_box_[1][y]) * size_t(src_pitch)),
                    reinterpret_cast<const __fp16*>(src_f16 + size_t(gy_box_[2][y]) * size_t(src_pitch)),
                    reinterpret_cast<const __fp16*>(src_f16 + size_t(gy_box_[3][y]) * size_t(src_pitch)),
                };
                float* dst = dst_proxy + size_t(y) * size_t(grid_w_) * 3;
                int x = 0;
#if defined(__aarch64__)
                auto avg_cell = [&](int col) -> float16x4_t {
                    const int o0 = xb0[col], o1 = xb1[col], o2 = xb2[col], o3 = xb3[col];
                    float16x4_t acc = vadd_f16(vadd_f16(vld1_f16(rows[0] + o0), vld1_f16(rows[0] + o1)),
                                               vadd_f16(vld1_f16(rows[0] + o2), vld1_f16(rows[0] + o3)));
                    for (int ry = 1; ry < 4; ++ry) {
                        const __fp16* rr = rows[ry];
                        acc = vadd_f16(acc, vadd_f16(vadd_f16(vld1_f16(rr + o0), vld1_f16(rr + o1)),
                                                     vadd_f16(vld1_f16(rr + o2), vld1_f16(rr + o3))));
                    }
                    return vmul_f16(acc, v_q0625);
                };
                auto deint4 = [&](int base, float16x4_t& r4, float16x4_t& g4, float16x4_t& b4) {
                    const float16x4_t p0 = avg_cell(base + 0);
                    const float16x4_t p1 = avg_cell(base + 1);
                    const float16x4_t p2 = avg_cell(base + 2);
                    const float16x4_t p3 = avg_cell(base + 3);
                    const uint32x2_t a0 = vreinterpret_u32_f16(vtrn1_f16(p0, p1));
                    const uint32x2_t a1 = vreinterpret_u32_f16(vtrn2_f16(p0, p1));
                    const uint32x2_t b0 = vreinterpret_u32_f16(vtrn1_f16(p2, p3));
                    const uint32x2_t b1 = vreinterpret_u32_f16(vtrn2_f16(p2, p3));
                    r4 = vreinterpret_f16_u32(vtrn1_u32(a0, b0));
                    b4 = vreinterpret_f16_u32(vtrn2_u32(a0, b0));
                    g4 = vreinterpret_f16_u32(vtrn1_u32(a1, b1));
                };
                for (; x + 8 <= grid_w_; x += 8) {
                    float16x4_t r0, g0, b0, r1, g1, b1;
                    deint4(x + 0, r0, g0, b0);
                    deint4(x + 4, r1, g1, b1);
                    const float16x8_t pr = hexen_hdr::scrgb_to_perceptual_01_f16(vcombine_f16(r0, r1), v_iw);
                    const float16x8_t pg = hexen_hdr::scrgb_to_perceptual_01_f16(vcombine_f16(g0, g1), v_iw);
                    const float16x8_t pb = hexen_hdr::scrgb_to_perceptual_01_f16(vcombine_f16(b0, b1), v_iw);
                    const float32x4x3_t lo = {{
                        vcvt_f32_f16(vget_low_f16(pr)),
                        vcvt_f32_f16(vget_low_f16(pg)),
                        vcvt_f32_f16(vget_low_f16(pb)),
                    }};
                    const float32x4x3_t hi = {{
                        vcvt_f32_f16(vget_high_f16(pr)),
                        vcvt_f32_f16(vget_high_f16(pg)),
                        vcvt_f32_f16(vget_high_f16(pb)),
                    }};
                    vst3q_f32(dst + (x + 0) * 3, lo);
                    vst3q_f32(dst + (x + 4) * 3, hi);
                }
#endif
                for (; x < grid_w_; ++x) {
                    const int ox[4] = {xb0[x], xb1[x], xb2[x], xb3[x]};
                    float lr = 0.0f, lg = 0.0f, lb = 0.0f;
                    for (int ry = 0; ry < 4; ++ry) {
                        const __fp16* rr = rows[ry];
                        for (int rx = 0; rx < 4; ++rx) {
                            const int o = ox[rx];
                            lr += float(rr[o + 0]); lg += float(rr[o + 1]); lb += float(rr[o + 2]);
                        }
                    }
                    dst[x * 3 + 0] = hexen_hdr::scrgb_to_perceptual_01(lr * 0.0625f, iw);
                    dst[x * 3 + 1] = hexen_hdr::scrgb_to_perceptual_01(lg * 0.0625f, iw);
                    dst[x * 3 + 2] = hexen_hdr::scrgb_to_perceptual_01(lb * 0.0625f, iw);
                }
            }
            return;
        }
        const int* x0_arr = gx_off0_.data();
        const int* x1_arr = gx_off1_.data();
        const int* y0_arr = gy_y0_.data();
        const int* y1_arr = gy_y1_.data();
        const int y0 = (grid_h_ * band) / bands;
        const int y1 = (grid_h_ * (band + 1)) / bands;
        const float iw = std::max(1e-4f, inv_white_scale);
        const float16x4_t v_q25 = vdup_n_f16((__fp16)0.25f);
        const float16x8_t v_iw  = vdupq_n_f16((__fp16)iw);
        for (int y = y0; y < y1; ++y) {
            const __fp16* r0 = reinterpret_cast<const __fp16*>(src_f16 + size_t(y0_arr[y]) * size_t(src_pitch));
            const __fp16* r1 = reinterpret_cast<const __fp16*>(src_f16 + size_t(y1_arr[y]) * size_t(src_pitch));
            float* dst = dst_proxy + size_t(y) * size_t(grid_w_) * 3;
            int x = 0;
#if defined(__aarch64__)
            for (; x + 8 <= grid_w_; x += 8) {
                alignas(16) __fp16 avg8[32];
                for (int k = 0; k < 8; ++k) {
                    // gx_off0_[x] == pack_x0_[fx] * 4 == exact __fp16 element offset of RGBA16F pixel!
                    const int o0 = x0_arr[x + k];
                    const int o1 = x1_arr[x + k];
                    const float16x4_t s = vmul_f16(
                        vadd_f16(vadd_f16(vld1_f16(r0 + o0), vld1_f16(r0 + o1)),
                                 vadd_f16(vld1_f16(r1 + o0), vld1_f16(r1 + o1))),
                        v_q25);
                    vst1_f16(avg8 + k * 4, s);
                }
                const float16x8x4_t q = vld4q_f16(avg8);
                const float16x8_t pr = hexen_hdr::scrgb_to_perceptual_01_f16(q.val[0], v_iw);
                const float16x8_t pg = hexen_hdr::scrgb_to_perceptual_01_f16(q.val[1], v_iw);
                const float16x8_t pb = hexen_hdr::scrgb_to_perceptual_01_f16(q.val[2], v_iw);
                const float32x4x3_t lo = {{
                    vcvt_f32_f16(vget_low_f16(pr)),
                    vcvt_f32_f16(vget_low_f16(pg)),
                    vcvt_f32_f16(vget_low_f16(pb)),
                }};
                const float32x4x3_t hi = {{
                    vcvt_f32_f16(vget_high_f16(pr)),
                    vcvt_f32_f16(vget_high_f16(pg)),
                    vcvt_f32_f16(vget_high_f16(pb)),
                }};
                vst3q_f32(dst + (x + 0) * 3, lo);
                vst3q_f32(dst + (x + 4) * 3, hi);
            }
#endif
            for (; x < grid_w_; ++x) {
                const int o0 = x0_arr[x], o1 = x1_arr[x];
                const float lr = 0.25f * (float(r0[o0 + 0]) + float(r0[o1 + 0]) + float(r1[o0 + 0]) + float(r1[o1 + 0]));
                const float lg = 0.25f * (float(r0[o0 + 1]) + float(r0[o1 + 1]) + float(r1[o0 + 1]) + float(r1[o1 + 1]));
                const float lb = 0.25f * (float(r0[o0 + 2]) + float(r0[o1 + 2]) + float(r1[o0 + 2]) + float(r1[o1 + 2]));
                dst[x * 3 + 0] = hexen_hdr::scrgb_to_perceptual_01(lr, iw);
                dst[x * 3 + 1] = hexen_hdr::scrgb_to_perceptual_01(lg, iw);
                dst[x * 3 + 2] = hexen_hdr::scrgb_to_perceptual_01(lb, iw);
            }
        }
    }

    void downsample_proxy_rgba16f(const uint8_t* src_f16, int src_pitch,
                                  std::vector<float>& dst_proxy, float inv_white_scale,
                                  returnal_fast::ThreadPool& pool) const {
        if (dst_proxy.size() != size_t(grid_h_) * grid_w_ * 3) {
            dst_proxy.resize(size_t(grid_h_) * grid_w_ * 3);
        }
        pool.parallel_for([&](int band, int bands) {
            downsample_proxy_band_rgba16f(src_f16, src_pitch, dst_proxy.data(), inv_white_scale, band, bands);
        });
    }

    // Exact continuous 2D box-area integral over each foveated cell's source footprint [fovAxis(c), fovAxis(c+1)),
    // serving as the bit-exact CPU reference for Vulkan --foveate-area (textureBoxFilterQCOM).
    void downsample_proxy_foveated_area_rgba16f(const uint8_t* src_f16, int src_pitch,
                                                std::vector<float>& dst_proxy, float inv_white_scale,
                                                returnal_fast::ThreadPool& pool) const {
        if (!foveated_grid_) {
            downsample_proxy_rgba16f(src_f16, src_pitch, dst_proxy, inv_white_scale, pool);
            return;
        }
        if (dst_proxy.size() != size_t(grid_h_) * size_t(grid_w_) * 3u) {
            dst_proxy.resize(size_t(grid_h_) * size_t(grid_w_) * 3u);
        }
        const float iw = std::max(1e-4f, inv_white_scale);
        const auto& ax = foveated_layout_.x;
        const auto& ay = foveated_layout_.y;
        pool.parallel_for([&](int band, int bands) {
            const int y0 = (grid_h_ * band) / bands;
            const int y1 = (grid_h_ * (band + 1)) / bands;
            for (int y = y0; y < y1; ++y) {
                const int fy = std::clamp(y - off_y_, 0, fit_h_ - 1);
                const double ay0 = std::clamp(ay.transform(double(fy), true) * double(src_h_) / double(ay.reference), 0.0, double(src_h_));
                const double ay1 = std::clamp(ay.transform(double(fy) + 1.0, true) * double(src_h_) / double(ay.reference), ay0 + 1e-4, double(src_h_));
                const int sy0 = std::clamp(int(std::floor(ay0)), 0, src_h_ - 1);
                const int sy1 = std::clamp(int(std::floor(ay1 - 1e-6)), sy0, src_h_ - 1);
                float* dst = dst_proxy.data() + size_t(y) * size_t(grid_w_) * 3u;
                for (int x = 0; x < grid_w_; ++x) {
                    const int fx = std::clamp(x - off_x_, 0, fit_w_ - 1);
                    const double ax0 = std::clamp(ax.transform(double(fx), true) * double(src_w_) / double(ax.reference), 0.0, double(src_w_));
                    const double ax1 = std::clamp(ax.transform(double(fx) + 1.0, true) * double(src_w_) / double(ax.reference), ax0 + 1e-4, double(src_w_));
                    const int sx0 = std::clamp(int(std::floor(ax0)), 0, src_w_ - 1);
                    const int sx1 = std::clamp(int(std::floor(ax1 - 1e-6)), sx0, src_w_ - 1);
                    double acc[3] = {0.0, 0.0, 0.0};
                    double wtot = 0.0;
                    for (int sy = sy0; sy <= sy1; ++sy) {
                        const double wy = std::max(0.0, std::min(ay1, double(sy + 1)) - std::max(ay0, double(sy)));
                        if (wy <= 0.0) continue;
                        const __fp16* row = reinterpret_cast<const __fp16*>(src_f16 + size_t(sy) * size_t(src_pitch));
                        double rrow = 0.0, grow = 0.0, brow = 0.0, wxsum = 0.0;
                        for (int sx = sx0; sx <= sx1; ++sx) {
                            const double wx = std::max(0.0, std::min(ax1, double(sx + 1)) - std::max(ax0, double(sx)));
                            if (wx <= 0.0) continue;
                            rrow += double(float(row[sx * 4 + 0])) * wx;
                            grow += double(float(row[sx * 4 + 1])) * wx;
                            brow += double(float(row[sx * 4 + 2])) * wx;
                            wxsum += wx;
                        }
                        acc[0] += rrow * wy;
                        acc[1] += grow * wy;
                        acc[2] += brow * wy;
                        wtot += wxsum * wy;
                    }
                    const double invw = (wtot > 1e-9) ? (1.0 / wtot) : 0.0;
                    dst[x * 3 + 0] = hexen_hdr::scrgb_to_perceptual_01(float(acc[0] * invw), iw);
                    dst[x * 3 + 1] = hexen_hdr::scrgb_to_perceptual_01(float(acc[1] * invw), iw);
                    dst[x * 3 + 2] = hexen_hdr::scrgb_to_perceptual_01(float(acc[2] * invw), iw);
                }
            }
        });
    }

    void downsample_proxy_foveated_area_bgra(const uint8_t* src_bgra, int src_pitch,
                                             std::vector<float>& dst_proxy,
                                             returnal_fast::ThreadPool& pool) const {
        if (!foveated_grid_) {
            downsample_proxy(src_bgra, src_pitch, dst_proxy, pool);
            return;
        }
        if (dst_proxy.size() != size_t(grid_h_) * size_t(grid_w_) * 3u) {
            dst_proxy.resize(size_t(grid_h_) * size_t(grid_w_) * 3u);
        }
        const auto& ax = foveated_layout_.x;
        const auto& ay = foveated_layout_.y;
        pool.parallel_for([&](int band, int bands) {
            const int y0 = (grid_h_ * band) / bands;
            const int y1 = (grid_h_ * (band + 1)) / bands;
            for (int y = y0; y < y1; ++y) {
                const int fy = std::clamp(y - off_y_, 0, fit_h_ - 1);
                const double ay0 = std::clamp(ay.transform(double(fy), true) * double(src_h_) / double(ay.reference), 0.0, double(src_h_));
                const double ay1 = std::clamp(ay.transform(double(fy) + 1.0, true) * double(src_h_) / double(ay.reference), ay0 + 1e-4, double(src_h_));
                const int sy0 = std::clamp(int(std::floor(ay0)), 0, src_h_ - 1);
                const int sy1 = std::clamp(int(std::floor(ay1 - 1e-6)), sy0, src_h_ - 1);
                float* dst = dst_proxy.data() + size_t(y) * size_t(grid_w_) * 3u;
                for (int x = 0; x < grid_w_; ++x) {
                    const int fx = std::clamp(x - off_x_, 0, fit_w_ - 1);
                    const double ax0 = std::clamp(ax.transform(double(fx), true) * double(src_w_) / double(ax.reference), 0.0, double(src_w_));
                    const double ax1 = std::clamp(ax.transform(double(fx) + 1.0, true) * double(src_w_) / double(ax.reference), ax0 + 1e-4, double(src_w_));
                    const int sx0 = std::clamp(int(std::floor(ax0)), 0, src_w_ - 1);
                    const int sx1 = std::clamp(int(std::floor(ax1 - 1e-6)), sx0, src_w_ - 1);
                    double acc[3] = {0.0, 0.0, 0.0};
                    double wtot = 0.0;
                    for (int sy = sy0; sy <= sy1; ++sy) {
                        const double wy = std::max(0.0, std::min(ay1, double(sy + 1)) - std::max(ay0, double(sy)));
                        if (wy <= 0.0) continue;
                        const uint8_t* row = src_bgra + size_t(sy) * size_t(src_pitch);
                        double rrow = 0.0, grow = 0.0, brow = 0.0, wxsum = 0.0;
                        for (int sx = sx0; sx <= sx1; ++sx) {
                            const double wx = std::max(0.0, std::min(ax1, double(sx + 1)) - std::max(ax0, double(sx)));
                            if (wx <= 0.0) continue;
                            brow += double(row[sx * 4 + 0]) * wx;
                            grow += double(row[sx * 4 + 1]) * wx;
                            rrow += double(row[sx * 4 + 2]) * wx;
                            wxsum += wx;
                        }
                        acc[0] += rrow * wy;
                        acc[1] += grow * wy;
                        acc[2] += brow * wy;
                        wtot += wxsum * wy;
                    }
                    const double invw = (wtot > 1e-9) ? (1.0 / (wtot * 255.0)) : 0.0;
                    dst[x * 3 + 0] = float(acc[0] * invw);
                    dst[x * 3 + 1] = float(acc[1] * invw);
                    dst[x * 3 + 2] = float(acc[2] * invw);
                }
            }
        });
    }

    void downsample_proxy_pair_rgba16f(const uint8_t* src_f16, int src_pitch,
                                       std::vector<float>& dst_p1,
                                       const UniversalTeacherEngine& e2,
                                       std::vector<float>& dst_p2,
                                       float inv_white_scale,
                                       returnal_fast::ThreadPool& pool) const {
        const size_t n1 = size_t(grid_h_) * grid_w_ * 3;
        const size_t n2 = size_t(e2.grid_h_) * e2.grid_w_ * 3;
        if (dst_p1.size() != n1) dst_p1.resize(n1);
        if (dst_p2.size() != n2) dst_p2.resize(n2);
        pool.parallel_for([&](int band, int bands) {
            downsample_proxy_band_rgba16f(src_f16, src_pitch, dst_p1.data(), inv_white_scale, band, bands);
            e2.downsample_proxy_band_rgba16f(src_f16, src_pitch, dst_p2.data(), inv_white_scale, band, bands);
        });
    }

    // 2. Async NPU thread runs front-end directly from pre-downsampled proxy (no access to WGC staging!)
    void run_front_from_proxy(Slot& S, const std::vector<float>& in_proxy,
                              uint16_t* dst_npu_u16, returnal_fast::ThreadPool& pool) {
        ensure_scratches(pool.size());
        if (&in_proxy != &S.proxy) promote_slot_proxy_to_history(S);
        S.proxy = in_proxy;
        run_front_core_ptr(S, S.proxy.data(), dst_npu_u16, pool);
    }

    // Zero-copy pure-Hexagon front-end reading caller-owned proxy buffer directly (eliminates 737 KB-1.03 MiB copy!).
    void run_front_from_proxy_nocopy(Slot& S, const std::vector<float>& in_proxy,
                                     uint16_t* dst_npu_u16, returnal_fast::ThreadPool& pool) {
        ensure_scratches(pool.size());
        if (is_pure_ && fast_npu_lift_) {
            run_front_core_ptr(S, in_proxy.data(), dst_npu_u16, pool);
            return;
        }
        if (&in_proxy != &S.proxy) promote_slot_proxy_to_history(S);
        S.proxy = in_proxy;
        run_front_core_ptr(S, S.proxy.data(), dst_npu_u16, pool);
    }

    static inline void lift_pure_4px_neon(
        const __fp16* __restrict__ wl,
        const __fp16* __restrict__ noise_px4,
        float16x4_t vcr, float16x4_t vcg, float16x4_t vcb,
        float16x4_t hr, float16x4_t hg, float16x4_t hb,
        uint16_t* __restrict__ qdst_4px,
        float32x4_t visc, float32x4_t vzp,
        bool custom_cond, float16x8_t v_style_h, float16x8_t v_tone_h, float16x8_t v_struct_h) {
        const float16x4x3_t nrgb = vld3_f16(noise_px4);
        const float16x4_t vn0 = nrgb.val[0], vn1 = nrgb.val[1], vn2 = nrgb.val[2];
        const float16x8_t vzero_h = vdupq_n_f16((__fp16)0.0f);
        uint16_t* q0 = qdst_4px + 0 * 32;
        uint16_t* q1 = qdst_4px + 1 * 32;
        uint16_t* q2 = qdst_4px + 2 * 32;
        uint16_t* q3 = qdst_4px + 3 * 32;
        for (int K = 0; K < 4; ++K) {
            const __fp16* wk = wl + K * 8;
            float16x8_t b = vld1q_f16(wk + 0 * 32);
            float16x8_t c0 = vfmaq_lane_f16(vzero_h, b, vn0, 0);
            float16x8_t c1 = vfmaq_lane_f16(vzero_h, b, vn0, 1);
            float16x8_t c2 = vfmaq_lane_f16(vzero_h, b, vn0, 2);
            float16x8_t c3 = vfmaq_lane_f16(vzero_h, b, vn0, 3);
            #define LIFT4_FMA(ROW, VEC) do { \
                b = vld1q_f16(wk + (ROW) * 32); \
                c0 = vfmaq_lane_f16(c0, b, (VEC), 0); \
                c1 = vfmaq_lane_f16(c1, b, (VEC), 1); \
                c2 = vfmaq_lane_f16(c2, b, (VEC), 2); \
                c3 = vfmaq_lane_f16(c3, b, (VEC), 3); \
            } while (0)
            #define LIFT4_ADD(ROW) do { \
                b = vld1q_f16(wk + (ROW) * 32); \
                c0 = vaddq_f16(c0, b); c1 = vaddq_f16(c1, b); \
                c2 = vaddq_f16(c2, b); c3 = vaddq_f16(c3, b); \
            } while (0)
            #define LIFT4_SUB(ROW) do { \
                b = vld1q_f16(wk + (ROW) * 32); \
                c0 = vsubq_f16(c0, b); c1 = vsubq_f16(c1, b); \
                c2 = vsubq_f16(c2, b); c3 = vsubq_f16(c3, b); \
            } while (0)
            #define LIFT4_SCALED(ROW, SV) do { \
                b = vld1q_f16(wk + (ROW) * 32); \
                c0 = vfmaq_f16(c0, b, (SV)); c1 = vfmaq_f16(c1, b, (SV)); \
                c2 = vfmaq_f16(c2, b, (SV)); c3 = vfmaq_f16(c3, b, (SV)); \
            } while (0)
            LIFT4_FMA(1, vn1); LIFT4_FMA(2, vn2);
            LIFT4_ADD(3);
            LIFT4_FMA(4, vcr); LIFT4_FMA(5, vcg); LIFT4_FMA(6, vcb);
            LIFT4_FMA(7, hr); LIFT4_FMA(8, hg); LIFT4_FMA(9, hb);
            if (custom_cond) {
                LIFT4_SCALED(10, v_style_h);
                LIFT4_SCALED(11, v_tone_h);
                LIFT4_SCALED(12, v_struct_h);
            } else {
                // k=10 is exact 0.0f
                LIFT4_ADD(11); LIFT4_ADD(12);
            }
            LIFT4_SUB(13); LIFT4_SUB(14);
            // k=15 is exact 0.0f
            #undef LIFT4_FMA
            #undef LIFT4_ADD
            #undef LIFT4_SUB
            #undef LIFT4_SCALED
            vst1q_u16(q0 + K * 8, hexen::quantize_lift(c0, visc, vzp));
            vst1q_u16(q1 + K * 8, hexen::quantize_lift(c1, visc, vzp));
            vst1q_u16(q2 + K * 8, hexen::quantize_lift(c2, visc, vzp));
            vst1q_u16(q3 + K * 8, hexen::quantize_lift(c3, visc, vzp));
        }
    }

    // 3. Async NPU thread copies completed edit_grid & its matching source proxy into buffer slot
    void copy_edit_proxy(const Slot& S, std::vector<float>& dst_edit, std::vector<float>& dst_proxy) const {
        dst_edit = S.edit_grid;
        dst_proxy = S.proxy;
    }

    // Chained 2x helpers (zero duplicate full-res compose; ~0.15 ms total CPU bridge between Pass 1 & Pass 2!):
    // 3a. Decode Pass-1 pure-Hexagon U16 head -> signed Pass-1 delta_grid at (grid_w_, grid_h_)
    template<bool apply_to_proxy = false>
    void decode_raw_delta_grid_ptr(const float* proxy_ptr, const uint16_t* src_npu_u16,
                                   std::vector<float>& out_delta, returnal_fast::ThreadPool& pool,
                                   uint16_t* dst_npu_u16 = nullptr) const {
        if (!uses_white_point_decode()) {
            decode_raw_delta_grid_impl<apply_to_proxy, 0>(proxy_ptr, src_npu_u16, out_delta, pool, dst_npu_u16);
        } else if (!legacy_bright_) {
            decode_raw_delta_grid_impl<apply_to_proxy, 1>(proxy_ptr, src_npu_u16, out_delta, pool, dst_npu_u16);
        } else if (white_point_scale_ > 1.001f) {
            decode_raw_delta_grid_impl<apply_to_proxy, 3>(proxy_ptr, src_npu_u16, out_delta, pool, dst_npu_u16);
        } else {
            decode_raw_delta_grid_impl<apply_to_proxy, 2>(proxy_ptr, src_npu_u16, out_delta, pool, dst_npu_u16);
        }
    }

    template<bool apply_to_proxy, int WpMode>
    void decode_raw_delta_grid_impl(const float* proxy_ptr, const uint16_t* src_npu_u16,
                                    std::vector<float>& out_delta, returnal_fast::ThreadPool& pool,
                                    uint16_t* dst_npu_u16 = nullptr) const {
        if (out_delta.size() != size_t(grid_h_) * grid_w_ * 3) {
            out_delta.resize(size_t(grid_h_) * grid_w_ * 3);
        }
        const float sc025 = 0.25f * W_.out_scale;
        const float zp = float(W_.out_zp);
        const float wp = white_point_scale_;
        const float inv_wp = 1.0f / wp;
        const float knee = white_point_knee_;
        const bool fuse_lift = apply_to_proxy && (dst_npu_u16 != nullptr) &&
                               is_pure_ && fast_npu_lift_ &&
                               field_w_ == grid_w_ && field_h_ >= grid_h_ && field_h_ < 2 * grid_h_ &&
                               (field_w_ % 8 == 0);
        const float inv_in_sc = fuse_lift ? (1.0f / W_.in_scale) : 0.0f;
        const float in_zp = fuse_lift ? float(W_.in_zp) : 0.0f;
        const bool custom_cond = fuse_lift && has_custom_conditioning();
        const __fp16 k_style = (__fp16)nr_style_;
        const __fp16 k_tone = (__fp16)nr_tone_;
        const __fp16 k_struct = (__fp16)nr_structure_;
        const __fp16* __restrict__ wl = W_.lift;
        pool.parallel_for([&](int band, int bands) {
            const int r0 = (grid_h_ * band) / bands;
            const int r1 = (grid_h_ * (band + 1)) / bands;
            const float32x4_t v_zp = vdupq_n_f32(zp), v_sc025 = vdupq_n_f32(sc025);
            const float32x4_t v_zero = vdupq_n_f32(0.0f), v_one = vdupq_n_f32(1.0f);
            const float32x4_t v_half = vdupq_n_f32(0.5f), v_0125 = vdupq_n_f32(0.125f);
            const float32x4_t v_wp = vdupq_n_f32(wp), v_inv_wp = vdupq_n_f32(inv_wp);
            const float32x4_t v_knee = vdupq_n_f32(knee);
            const float32x4_t visc = vdupq_n_f32(inv_in_sc), vzp_in = vdupq_n_f32(in_zp);
            const float16x8_t v_style_h = vdupq_n_f16(k_style);
            const float16x8_t v_tone_h = vdupq_n_f16(k_tone);
            const float16x8_t v_struct_h = vdupq_n_f16(k_struct);
            auto norm_center = [&](float32x4_t v) {
                if constexpr (WpMode != 0) v = vminq_f32(vmaxq_f32(vmulq_f32(v, v_inv_wp), v_zero), v_one);
                return vcvt_f16_f32(vmulq_f32(vsubq_f32(v, v_half), v_0125));
            };
            for (int r = r0; r < r1; ++r) {
                const uint16_t* qrow = src_npu_u16 + (size_t(r) * field_w_) * 4;
                const float* prx = proxy_ptr + (size_t(r) * grid_w_) * 3;
                float* dst = out_delta.data() + (size_t(r) * grid_w_) * 3;
                const int mirror_y = 2 * grid_h_ - 2 - r;
                const bool has_mirror = fuse_lift && (mirror_y >= grid_h_ && mirror_y < field_h_);
                const __fp16* nrow = fuse_lift ? (noise_.data() + size_t(r) * field_w_ * 3) : nullptr;
                uint16_t* qdst_row = fuse_lift ? (dst_npu_u16 + size_t(r) * field_w_ * 32) : nullptr;
                const __fp16* nrow_m = has_mirror ? (noise_.data() + size_t(mirror_y) * field_w_ * 3) : nullptr;
                uint16_t* qdst_row_m = has_mirror ? (dst_npu_u16 + size_t(mirror_y) * field_w_ * 32) : nullptr;
                int c = 0;
                for (; c + 8 <= grid_w_; c += 8) {
                    uint16x8x4_t q4 = vld4q_u16(qrow + c * 4);
                    auto deq4 = [&](uint16x4_t u4) {
                        return vmulq_f32(vsubq_f32(vcvtq_f32_u32(vmovl_u16(u4)), v_zp), v_sc025);
                    };
                    auto half4 = [&](int off, uint16x4_t q0, uint16x4_t q1, uint16x4_t q2) {
                        float32x4x3_t p = vld3q_f32(prx + (c + off) * 3);
                        float32x4x3_t d;
                        if constexpr (WpMode == 1) {
                            // First pass of 2x chain always uses g = 1.0f.
                            white_point_edit_rgb3_f32(p, p, deq4(q0), deq4(q1), deq4(q2),
                                                      v_wp, v_inv_wp, v_one, v_one, v_knee,
                                                      d.val[0], d.val[1], d.val[2]);
                        } else if constexpr (WpMode == 2 || WpMode == 3) {
                            white_point_edit_legacy_rgb3_f32<WpMode == 3>(p, p, deq4(q0), deq4(q1), deq4(q2), v_wp, v_inv_wp,
                                                                          d.val[0], d.val[1], d.val[2]);
                        } else {
                            d.val[0] = vsubq_f32(vminq_f32(vmaxq_f32(vaddq_f32(p.val[0], deq4(q0)), v_zero), v_one), p.val[0]);
                            d.val[1] = vsubq_f32(vminq_f32(vmaxq_f32(vaddq_f32(p.val[1], deq4(q1)), v_zero), v_one), p.val[1]);
                            d.val[2] = vsubq_f32(vminq_f32(vmaxq_f32(vaddq_f32(p.val[2], deq4(q2)), v_zero), v_one), p.val[2]);
                        }
                        // Same-grid pass 2 consumes the clamped sum immediately.
                        // Keep the original FP32 subtract/add rounding, even near black.
                        if constexpr (apply_to_proxy) {
                            for (int k = 0; k < 3; ++k)
                                d.val[k] = vminq_f32(vmaxq_f32(vaddq_f32(p.val[k], d.val[k]), v_zero), v_one);
                        }
                        vst3q_f32(dst + (c + off) * 3, d);
                        if constexpr (apply_to_proxy) {
                            if (fuse_lift) {
                                const float16x4_t vcr = norm_center(d.val[0]);
                                const float16x4_t vcg = norm_center(d.val[1]);
                                const float16x4_t vcb = norm_center(d.val[2]);
                                const int col = c + off;
                                lift_pure_4px_neon(wl, nrow + col * 3, vcr, vcg, vcb, vcr, vcg, vcb,
                                                   qdst_row + col * 32, visc, vzp_in, custom_cond,
                                                   v_style_h, v_tone_h, v_struct_h);
                                if (has_mirror) {
                                    lift_pure_4px_neon(wl, nrow_m + col * 3, vcr, vcg, vcb, vcr, vcg, vcb,
                                                       qdst_row_m + col * 32, visc, vzp_in, custom_cond,
                                                       v_style_h, v_tone_h, v_struct_h);
                                }
                            }
                        }
                    };
                    half4(0, vget_low_u16(q4.val[0]), vget_low_u16(q4.val[1]), vget_low_u16(q4.val[2]));
                    half4(4, vget_high_u16(q4.val[0]), vget_high_u16(q4.val[1]), vget_high_u16(q4.val[2]));
                }
                for (; c < grid_w_; ++c) {
                    const float h0 = (float(qrow[c * 4 + 0]) - zp) * sc025;
                    const float h1 = (float(qrow[c * 4 + 1]) - zp) * sc025;
                    const float h2 = (float(qrow[c * 4 + 2]) - zp) * sc025;
                    const float pr = prx[c * 3 + 0], pg = prx[c * 3 + 1], pb = prx[c * 3 + 2];
                    if constexpr (WpMode == 1) {
                        dst[c * 3 + 0] = white_point_edit_scalar(pr, pr, h0, wp, inv_wp, 1.0f, knee);
                        dst[c * 3 + 1] = white_point_edit_scalar(pg, pg, h1, wp, inv_wp, 1.0f, knee);
                        dst[c * 3 + 2] = white_point_edit_scalar(pb, pb, h2, wp, inv_wp, 1.0f, knee);
                    } else if constexpr (WpMode == 2 || WpMode == 3) {
                        dst[c * 3 + 0] = white_point_edit_legacy_scalar(pr, pr, h0, wp, inv_wp);
                        dst[c * 3 + 1] = white_point_edit_legacy_scalar(pg, pg, h1, wp, inv_wp);
                        dst[c * 3 + 2] = white_point_edit_legacy_scalar(pb, pb, h2, wp, inv_wp);
                    } else {
                        dst[c * 3 + 0] = std::clamp(pr + h0, 0.0f, 1.0f) - pr;
                        dst[c * 3 + 1] = std::clamp(pg + h1, 0.0f, 1.0f) - pg;
                        dst[c * 3 + 2] = std::clamp(pb + h2, 0.0f, 1.0f) - pb;
                    }
                    if constexpr (apply_to_proxy) {
                        for (int k = 0; k < 3; ++k)
                            dst[c * 3 + k] = std::clamp(prx[c * 3 + k] + dst[c * 3 + k], 0.0f, 1.0f);
                    }
                }
            }
        });
    }

    void decode_raw_delta_grid(const Slot& S, const uint16_t* src_npu_u16,
                               std::vector<float>& out_delta, returnal_fast::ThreadPool& pool) const {
        decode_raw_delta_grid_ptr(S.proxy.data(), src_npu_u16, out_delta, pool);
    }

    // The baseline belongs to the caller. S.proxy holds the new RGB for pass 2.
    void lift_same_grid_pass2(Slot& S, const std::vector<float>& baseline,
                              const uint16_t* out1, uint16_t* in2, returnal_fast::ThreadPool& pool,
                              double* decode_ms = nullptr, double* lift_ms = nullptr, neural::Pass* pass = nullptr) {
        ensure_scratches(pool.size());
        promote_slot_proxy_to_history(S);
        using Clock = std::chrono::steady_clock;
        const bool want_t = (decode_ms != nullptr) || (lift_ms != nullptr);
        const auto start = want_t ? Clock::now() : Clock::time_point{};
        const bool fuse = !pass && is_pure_ && fast_npu_lift_ &&
                          field_w_ == grid_w_ && field_h_ >= grid_h_ && field_h_ < 2 * grid_h_ &&
                          (field_w_ % 8 == 0);
        decode_raw_delta_grid_ptr<true>(baseline.data(), out1, S.proxy, pool, fuse ? in2 : nullptr);
        if (fuse) {
            if (decode_ms) *decode_ms = 0.0;
            if (lift_ms) *lift_ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
            return;
        }
        const auto mid = (decode_ms || lift_ms) ? Clock::now() : Clock::time_point{};
        if(pass) conditioned_front(S,baseline,S.proxy,in2,pool,*pass);
        else run_front_core(S, in2, pool);
        if (decode_ms) *decode_ms = std::chrono::duration<double, std::milli>(mid - start).count();
        if (lift_ms) *lift_ms = std::chrono::duration<double, std::milli>(Clock::now() - mid).count();
    }

    // Active-rectangle pixel-center mapping from Pass-2 grid coord c2 -> Pass-1 grid coord in [0, w1-1].
    // Border cells outside Pass-2's active rectangle [off2, off2 + fit2 - 1] clamp to the nearest active
    // border cell, matching downsample_proxy()'s edge-extension rule before mapping pixel centers:
    //   x1 = off1 + ((xc + 0.5 - off2) / fit2) * fit1 - 0.5
    static inline float bridge_map_coord(int c2, int w2, int off2, int fit2,
                                         int w1, int off1, int fit1,
                                         bool legacy_unaligned) {
        if (legacy_unaligned) {
            const float s = float(w1) / float(w2);
            return std::clamp((float(c2) + 0.5f) * s - 0.5f, 0.0f, float(w1 - 1));
        }
        const int xc = std::clamp(c2, off2, off2 + fit2 - 1);
        const float x1_raw = float(off1) + ((float(xc) + 0.5f - float(off2)) / float(fit2)) * float(fit1) - 0.5f;
        return std::clamp(x1_raw, 0.0f, float(w1 - 1));
    }

    // 3b. Apply (and bilinearly upsample if coarse-to-fine) Pass-1 delta onto proxy0_hi -> lift Pass-2 U16 x0!
    // Pass-1 active rectangle (off1_x, off1_y, fit1_w, fit1_h) aligns pixel centers across mixed aspect-fitted grids.
    void apply_delta_and_lift_pass2(Slot& S, const std::vector<float>& delta1,
                                    int w1, int h1, int off1_x, int off1_y, int fit1_w, int fit1_h,
                                    const std::vector<float>& proxy0_hi,
                                    uint16_t* dst_npu_u16, returnal_fast::ThreadPool& pool,
                                    double* out_interp_ms = nullptr,
                                    double* out_lift2_ms = nullptr,
                                    bool legacy_unaligned = false,
                                    const foveated::Plan* plan = nullptr, neural::Pass* pass = nullptr) {
        ensure_scratches(pool.size());
        promote_slot_proxy_to_history(S);
        const bool want_t = (out_interp_ms != nullptr) || (out_lift2_ms != nullptr);
        const auto t_beg = want_t ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        const size_t need = size_t(grid_h_) * grid_w_ * 3;
        if (S.proxy.size() != need) S.proxy.resize(need);
        const bool fuse_lift = is_pure_ && fast_npu_lift_ && !pass &&
                               field_w_ == grid_w_ && field_h_ >= grid_h_ && field_h_ < 2 * grid_h_ &&
                               (field_w_ % 4 == 0);
        const float inv_in_sc = fuse_lift ? (1.0f / W_.in_scale) : 0.0f;
        const float in_zp = fuse_lift ? float(W_.in_zp) : 0.0f;
        const bool custom_wp = fuse_lift && has_custom_white_point();
        const float inv_wp = 1.0f / white_point_scale_;
        const bool custom_cond = fuse_lift && has_custom_conditioning();
        const __fp16 k_style = (__fp16)nr_style_;
        const __fp16 k_tone = (__fp16)nr_tone_;
        const __fp16 k_struct = (__fp16)nr_structure_;
        const __fp16* __restrict__ wl = W_.lift;
        if ((!plan || plan->shared()) && w1 == grid_w_ && h1 == grid_h_ &&
            off1_x == off_x_ && off1_y == off_y_ &&
            fit1_w == fit_w_ && fit1_h == fit_h_) {
            const float* __restrict__ p0 = proxy0_hi.data();
            const float* __restrict__ d1 = delta1.data();
            float* __restrict__ dst = S.proxy.data();
            if (fuse_lift) {
                pool.parallel_for([&](int band, int bands) {
                    const int r0 = (grid_h_ * band) / bands;
                    const int r1 = (grid_h_ * (band + 1)) / bands;
                    const float32x4_t v_zero = vdupq_n_f32(0.0f), v_one = vdupq_n_f32(1.0f);
                    const float32x4_t v_half = vdupq_n_f32(0.5f), v_0125 = vdupq_n_f32(0.125f);
                    const float32x4_t v_inv_wp = vdupq_n_f32(inv_wp);
                    const float32x4_t visc = vdupq_n_f32(inv_in_sc), vzp = vdupq_n_f32(in_zp);
                    const float16x8_t v_style_h = vdupq_n_f16(k_style);
                    const float16x8_t v_tone_h = vdupq_n_f16(k_tone);
                    const float16x8_t v_struct_h = vdupq_n_f16(k_struct);
                    auto run_rows = [&](auto wp_tag) {
                        constexpr bool CWp = decltype(wp_tag)::value;
                        auto norm_center = [&](float32x4_t v) {
                            if constexpr (CWp) v = vminq_f32(vmaxq_f32(vmulq_f32(v, v_inv_wp), v_zero), v_one);
                            return vcvt_f16_f32(vmulq_f32(vsubq_f32(v, v_half), v_0125));
                        };
                        for (int r = r0; r < r1; ++r) {
                            const float* __restrict__ pr = p0 + size_t(r) * grid_w_ * 3;
                            const float* __restrict__ dr = d1 + size_t(r) * grid_w_ * 3;
                            float* __restrict__ dstr = dst + size_t(r) * grid_w_ * 3;
                            const int mirror_y = 2 * grid_h_ - 2 - r;
                            const bool has_mirror = (mirror_y >= grid_h_ && mirror_y < field_h_);
                            const __fp16* nrow = noise_.data() + size_t(r) * field_w_ * 3;
                            uint16_t* qrow = dst_npu_u16 + size_t(r) * field_w_ * 32;
                            const __fp16* nrow_m = has_mirror ? (noise_.data() + size_t(mirror_y) * field_w_ * 3) : nullptr;
                            uint16_t* qrow_m = has_mirror ? (dst_npu_u16 + size_t(mirror_y) * field_w_ * 32) : nullptr;
                            for (int c = 0; c < grid_w_; c += 4) {
                                const float32x4x3_t vp = vld3q_f32(pr + c * 3);
                                const float32x4x3_t vd = vld3q_f32(dr + c * 3);
                                float32x4x3_t vout;
                                vout.val[0] = vminq_f32(vmaxq_f32(vaddq_f32(vp.val[0], vd.val[0]), v_zero), v_one);
                                vout.val[1] = vminq_f32(vmaxq_f32(vaddq_f32(vp.val[1], vd.val[1]), v_zero), v_one);
                                vout.val[2] = vminq_f32(vmaxq_f32(vaddq_f32(vp.val[2], vd.val[2]), v_zero), v_one);
                                vst3q_f32(dstr + c * 3, vout);
                                const float16x4_t vcr = norm_center(vout.val[0]);
                                const float16x4_t vcg = norm_center(vout.val[1]);
                                const float16x4_t vcb = norm_center(vout.val[2]);
                                lift_pure_4px_neon(wl, nrow + c * 3, vcr, vcg, vcb, vcr, vcg, vcb,
                                                   qrow + c * 32, visc, vzp, custom_cond, v_style_h, v_tone_h, v_struct_h);
                                if (has_mirror) {
                                    lift_pure_4px_neon(wl, nrow_m + c * 3, vcr, vcg, vcb, vcr, vcg, vcb,
                                                       qrow_m + c * 32, visc, vzp, custom_cond, v_style_h, v_tone_h, v_struct_h);
                                }
                            }
                        }
                    };
                    if (custom_wp) run_rows(std::true_type{});
                    else run_rows(std::false_type{});
                });
                if (want_t) {
                    const double tot = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_beg).count();
                    if (out_interp_ms) *out_interp_ms = 0.0;
                    if (out_lift2_ms) *out_lift2_ms = tot;
                }
                return;
            }
            pool.parallel_for([&](int band, int bands) {
                const size_t i0 = (need * size_t(band)) / size_t(bands);
                const size_t i1 = (need * size_t(band + 1)) / size_t(bands);
                size_t i = i0;
#if defined(__ARM_NEON) || defined(__aarch64__)
                const float32x4_t v_zero = vdupq_n_f32(0.0f);
                const float32x4_t v_one  = vdupq_n_f32(1.0f);
                for (; i + 16 <= i1; i += 16) {
                    vst1q_f32(dst + i +  0, vminq_f32(vmaxq_f32(vaddq_f32(vld1q_f32(p0 + i +  0), vld1q_f32(d1 + i +  0)), v_zero), v_one));
                    vst1q_f32(dst + i +  4, vminq_f32(vmaxq_f32(vaddq_f32(vld1q_f32(p0 + i +  4), vld1q_f32(d1 + i +  4)), v_zero), v_one));
                    vst1q_f32(dst + i +  8, vminq_f32(vmaxq_f32(vaddq_f32(vld1q_f32(p0 + i +  8), vld1q_f32(d1 + i +  8)), v_zero), v_one));
                    vst1q_f32(dst + i + 12, vminq_f32(vmaxq_f32(vaddq_f32(vld1q_f32(p0 + i + 12), vld1q_f32(d1 + i + 12)), v_zero), v_one));
                }
                for (; i + 4 <= i1; i += 4) {
                    vst1q_f32(dst + i, vminq_f32(vmaxq_f32(vaddq_f32(vld1q_f32(p0 + i), vld1q_f32(d1 + i)), v_zero), v_one));
                }
#endif
                for (; i < i1; ++i) {
                    dst[i] = std::clamp(p0[i] + d1[i], 0.0f, 1.0f);
                }
            });
        } else {
            // Cache horizontal & vertical active-rectangle interpolation indices/weights whenever geometry changes.
            if (bridge_cache_.w1 != w1 || bridge_cache_.h1 != h1 ||
                bridge_cache_.off1_x != off1_x || bridge_cache_.off1_y != off1_y ||
                bridge_cache_.fit1_w != fit1_w || bridge_cache_.fit1_h != fit1_h ||
                bridge_cache_.w2 != grid_w_ || bridge_cache_.h2 != grid_h_ ||
                bridge_cache_.off2_x != off_x_ || bridge_cache_.off2_y != off_y_ ||
                bridge_cache_.fit2_w != fit_w_ || bridge_cache_.fit2_h != fit_h_ ||
                bridge_cache_.legacy_unaligned != legacy_unaligned) {
                bridge_cache_.w1 = w1;
                bridge_cache_.h1 = h1;
                bridge_cache_.off1_x = off1_x;
                bridge_cache_.off1_y = off1_y;
                bridge_cache_.fit1_w = fit1_w;
                bridge_cache_.fit1_h = fit1_h;
                bridge_cache_.w2 = grid_w_;
                bridge_cache_.h2 = grid_h_;
                bridge_cache_.off2_x = off_x_;
                bridge_cache_.off2_y = off_y_;
                bridge_cache_.fit2_w = fit_w_;
                bridge_cache_.fit2_h = fit_h_;
                bridge_cache_.legacy_unaligned = legacy_unaligned;
                bridge_cache_.x0_3.resize(size_t(grid_w_));
                bridge_cache_.x1_3.resize(size_t(grid_w_));
                bridge_cache_.wx.resize(size_t(grid_w_));
                bridge_cache_.wx0.resize(size_t(grid_w_));
                bridge_cache_.y0.resize(size_t(grid_h_));
                bridge_cache_.y1.resize(size_t(grid_h_));
                bridge_cache_.wy.resize(size_t(grid_h_));
                bridge_cache_.wy0.resize(size_t(grid_h_));
                for (int c = 0; c < grid_w_; ++c) {
                    const float fx = plan ? foveated::bridge(c,off_x_,fit_w_,
                        plan->second.warped() ? &plan->second.map.x : nullptr,off1_x,plan->first.map.x)
                        : bridge_map_coord(c, grid_w_, off_x_, fit_w_,
                                                      w1, off1_x, fit1_w, legacy_unaligned);
                    const int x0 = int(std::floor(fx));
                    const int x1 = std::min(w1 - 1, x0 + 1);
                    const float wx = fx - float(x0);
                    bridge_cache_.x0_3[size_t(c)] = x0 * 3;
                    bridge_cache_.x1_3[size_t(c)] = x1 * 3;
                    bridge_cache_.wx[size_t(c)] = wx;
                    bridge_cache_.wx0[size_t(c)] = 1.0f - wx;
                }
                for (int r = 0; r < grid_h_; ++r) {
                    const float fy = plan ? foveated::bridge(r,off_y_,fit_h_,
                        plan->second.warped() ? &plan->second.map.y : nullptr,off1_y,plan->first.map.y)
                        : bridge_map_coord(r, grid_h_, off_y_, fit_h_,
                                                      h1, off1_y, fit1_h, legacy_unaligned);
                    const int y0 = int(std::floor(fy));
                    const int y1 = std::min(h1 - 1, y0 + 1);
                    const float wy = fy - float(y0);
                    bridge_cache_.y0[size_t(r)] = y0;
                    bridge_cache_.y1[size_t(r)] = y1;
                    bridge_cache_.wy[size_t(r)] = wy;
                    bridge_cache_.wy0[size_t(r)] = 1.0f - wy;
                }
            }
            const int* __restrict__ x0_3_arr = bridge_cache_.x0_3.data();
            const int* __restrict__ x1_3_arr = bridge_cache_.x1_3.data();
            const float* __restrict__ wx_arr = bridge_cache_.wx.data();
            const float* __restrict__ wx0_arr = bridge_cache_.wx0.data();
            const int* __restrict__ y0_arr = bridge_cache_.y0.data();
            const int* __restrict__ y1_arr = bridge_cache_.y1.data();
            const float* __restrict__ wy_arr = bridge_cache_.wy.data();
            const float* __restrict__ wy0_arr = bridge_cache_.wy0.data();

            pool.parallel_for([&](int band, int bands) {
                const int r0 = (grid_h_ * band) / bands;
                const int r1 = (grid_h_ * (band + 1)) / bands;
                auto run_rows = [&](auto wp_tag) {
                    [[maybe_unused]] constexpr bool CWp = decltype(wp_tag)::value;
#if defined(__ARM_NEON) || defined(__aarch64__)
                    const float32x4_t v_zero = vdupq_n_f32(0.0f);
                    const float32x4_t v_one  = vdupq_n_f32(1.0f);
                    const float32x4_t v_half = vdupq_n_f32(0.5f), v_0125 = vdupq_n_f32(0.125f);
                    const float32x4_t v_inv_wp = vdupq_n_f32(inv_wp);
                    const float32x4_t visc = vdupq_n_f32(inv_in_sc), vzp = vdupq_n_f32(in_zp);
                    const float16x8_t v_style_h = vdupq_n_f16(k_style);
                    const float16x8_t v_tone_h = vdupq_n_f16(k_tone);
                    const float16x8_t v_struct_h = vdupq_n_f16(k_struct);
                    auto norm_center = [&](float32x4_t v) {
                        if constexpr (CWp) v = vminq_f32(vmaxq_f32(vmulq_f32(v, v_inv_wp), v_zero), v_one);
                        return vcvt_f16_f32(vmulq_f32(vsubq_f32(v, v_half), v_0125));
                    };
#endif
                    for (int r = r0; r < r1; ++r) {
                        const float wy = wy_arr[r];
                        const float wy0 = wy0_arr[r];
                        const float* __restrict__ d_r0 = delta1.data() + size_t(y0_arr[r]) * w1 * 3;
                        const float* __restrict__ d_r1 = delta1.data() + size_t(y1_arr[r]) * w1 * 3;
                        const float* __restrict__ p0 = proxy0_hi.data() + size_t(r) * grid_w_ * 3;
                        float* __restrict__ dst = S.proxy.data() + size_t(r) * grid_w_ * 3;
                        const int mirror_y = 2 * grid_h_ - 2 - r;
                        const bool has_mirror = fuse_lift && (mirror_y >= grid_h_ && mirror_y < field_h_);
                        const __fp16* nrow = fuse_lift ? (noise_.data() + size_t(r) * field_w_ * 3) : nullptr;
                        uint16_t* qrow = fuse_lift ? (dst_npu_u16 + size_t(r) * field_w_ * 32) : nullptr;
                        const __fp16* nrow_m = has_mirror ? (noise_.data() + size_t(mirror_y) * field_w_ * 3) : nullptr;
                        uint16_t* qrow_m = has_mirror ? (dst_npu_u16 + size_t(mirror_y) * field_w_ * 32) : nullptr;
                        int c = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
                        const float32x4_t v_wy0 = vdupq_n_f32(wy0);
                        const float32x4_t v_wy  = vdupq_n_f32(wy);
                        for (; c + 4 <= grid_w_; c += 4) {
                            const float32x4_t v_wx0 = vld1q_f32(wx0_arr + c);
                            const float32x4_t v_wx  = vld1q_f32(wx_arr + c);
                            const float32x4_t vw00 = vmulq_f32(v_wy0, v_wx0);
                            const float32x4_t vw01 = vmulq_f32(v_wy0, v_wx);
                            const float32x4_t vw10 = vmulq_f32(v_wy,  v_wx0);
                            const float32x4_t vw11 = vmulq_f32(v_wy,  v_wx);

                            const int o00 = x0_3_arr[c + 0], o01 = x0_3_arr[c + 1], o02 = x0_3_arr[c + 2], o03 = x0_3_arr[c + 3];
                            const int o10 = x1_3_arr[c + 0], o11 = x1_3_arr[c + 1], o12 = x1_3_arr[c + 2], o13 = x1_3_arr[c + 3];

                            const float32x4x3_t vp0 = vld3q_f32(p0 + c * 3);
                            float32x4x3_t vout;
                            for (int ch = 0; ch < 3; ++ch) {
                                const float a00[4] = {d_r0[o00 + ch], d_r0[o01 + ch], d_r0[o02 + ch], d_r0[o03 + ch]};
                                const float a01[4] = {d_r0[o10 + ch], d_r0[o11 + ch], d_r0[o12 + ch], d_r0[o13 + ch]};
                                const float a10[4] = {d_r1[o00 + ch], d_r1[o01 + ch], d_r1[o02 + ch], d_r1[o03 + ch]};
                                const float a11[4] = {d_r1[o10 + ch], d_r1[o11 + ch], d_r1[o12 + ch], d_r1[o13 + ch]};
                                float32x4_t acc = vaddq_f32(vmulq_f32(vld1q_f32(a00), vw00), vmulq_f32(vld1q_f32(a01), vw01));
                                acc = vaddq_f32(acc, vmulq_f32(vld1q_f32(a10), vw10));
                                acc = vaddq_f32(acc, vmulq_f32(vld1q_f32(a11), vw11));
                                vout.val[ch] = vminq_f32(vmaxq_f32(vaddq_f32(vp0.val[ch], acc), v_zero), v_one);
                            }
                            vst3q_f32(dst + c * 3, vout);
                            if (fuse_lift) {
                                const float16x4_t vcr = norm_center(vout.val[0]);
                                const float16x4_t vcg = norm_center(vout.val[1]);
                                const float16x4_t vcb = norm_center(vout.val[2]);
                                lift_pure_4px_neon(wl, nrow + c * 3, vcr, vcg, vcb, vcr, vcg, vcb,
                                                   qrow + c * 32, visc, vzp, custom_cond, v_style_h, v_tone_h, v_struct_h);
                                if (has_mirror) {
                                    lift_pure_4px_neon(wl, nrow_m + c * 3, vcr, vcg, vcb, vcr, vcg, vcb,
                                                       qrow_m + c * 32, visc, vzp, custom_cond, v_style_h, v_tone_h, v_struct_h);
                                }
                            }
                        }
#endif
                        for (; c < grid_w_; ++c) {
                            const int o0 = x0_3_arr[c], o1 = x1_3_arr[c];
                            const float wx0 = wx0_arr[c], wx = wx_arr[c];
                            const float w00 = wy0 * wx0, w01 = wy0 * wx, w10 = wy * wx0, w11 = wy * wx;
                            for (int ch = 0; ch < 3; ++ch) {
                                const float d = d_r0[o0 + ch] * w00 + d_r0[o1 + ch] * w01 +
                                                d_r1[o0 + ch] * w10 + d_r1[o1 + ch] * w11;
                                dst[c * 3 + ch] = std::clamp(p0[c * 3 + ch] + d, 0.0f, 1.0f);
                            }
                        }
                    }
                };
                if (custom_wp) run_rows(std::true_type{});
                else run_rows(std::false_type{});
            });
        }
        if (fuse_lift) {
            if (want_t) {
                const double tot = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_beg).count();
                if (out_interp_ms) *out_interp_ms = 0.0;
                if (out_lift2_ms) *out_lift2_ms = tot;
            }
            return;
        }
        const auto t_mid = want_t ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        if(pass) conditioned_front(S,proxy0_hi,S.proxy,dst_npu_u16,pool,*pass);
        else run_front_core(S, dst_npu_u16, pool);
        if (want_t) {
            const auto t_end = std::chrono::steady_clock::now();
            if (out_interp_ms) *out_interp_ms = std::chrono::duration<double, std::milli>(t_mid - t_beg).count();
            if (out_lift2_ms)  *out_lift2_ms  = std::chrono::duration<double, std::milli>(t_end - t_mid).count();
        }
    }

    // 3c. Decode Pass-2 pure-Hexagon U16 head -> total 2x edit (rgb2 - proxy0_hi) + static-pixel stabilizer!
    void decode_pass2_total_edit_into(Slot& S, const std::vector<float>& proxy0_hi,
                                      const uint16_t* src_npu_u16, float temporal_strength,
                                      std::vector<float>& dst_edit,
                                      returnal_fast::ThreadPool& pool,
                                      bool defer_history_to_published = false,
                                      size_t* out_history_copied_bytes = nullptr,
                                      __fp16* dst_fp16_rgba = nullptr,
                                      bool* out_fp16_written = nullptr) {
        decode_total_edit_into(S.proxy.data(), proxy0_hi, src_npu_u16, temporal_strength,
                               dst_edit, pool, defer_history_to_published, out_history_copied_bytes,
                               dst_fp16_rgba, out_fp16_written);
    }

    // For 1x, add_proxy and the baseline are the same immutable input.
    void decode_total_edit_into(const float* add_proxy, const std::vector<float>& proxy0_hi,
                                const uint16_t* src_npu_u16, float temporal_strength,
                                std::vector<float>& dst_edit, returnal_fast::ThreadPool& pool,
                                bool defer_history_to_published, size_t* out_history_copied_bytes,
                                __fp16* dst_fp16_rgba = nullptr,
                                bool* out_fp16_written = nullptr) {
        if (out_fp16_written) *out_fp16_written = false;
        ensure_scratches(pool.size());
        if (slots_.size() == 1 && &dst_edit == &slots_[0].edit_grid) promote_slot_edit_to_history(slots_[0]);
        const size_t need = size_t(grid_h_) * size_t(grid_w_) * 3;
        if (dst_edit.size() != need) dst_edit.resize(need);
        const bool use_temp = has_prev_ && (temporal_strength > 0.001f);
        const float max_alpha = std::clamp(temporal_strength, 0.0f, 0.85f);
        decode_pure_u16_neon(src_npu_u16, add_proxy, proxy0_hi.data(),
                             active_prev_proxy(), active_prev_edit(), dst_edit.data(),
                             use_temp, max_alpha, pool, dst_fp16_rgba);
        if (out_fp16_written && dst_fp16_rgba) *out_fp16_written = true;
        size_t copied_bytes = 0;
        if (!defer_history_to_published && (temporal_strength > 0.001f || !has_prev_)) {
            save_history(dst_edit,proxy0_hi,pool);
            copied_bytes = (need + proxy0_hi.size()) * sizeof(float);
        }
        if (out_history_copied_bytes) *out_history_copied_bytes = copied_bytes;
    }

    void decode_pass2_total_edit(Slot& S, std::vector<float>& proxy0_hi,
                                 const uint16_t* src_npu_u16, float temporal_strength,
                                 returnal_fast::ThreadPool& pool,
                                 __fp16* dst_fp16_rgba = nullptr,
                                 bool* out_fp16_written = nullptr) {
        promote_slot_edit_to_history(S);
        const bool can_swap_hist = (slots_.size() == 1 && &S == &slots_[0] &&
                                    S.edit_grid.size() == prev_edit_.size() &&
                                    proxy0_hi.size() == prev_proxy_.size());
        decode_pass2_total_edit_into(S, proxy0_hi, src_npu_u16, temporal_strength, S.edit_grid, pool,
                                     can_swap_hist, nullptr, dst_fp16_rgba, out_fp16_written);
        // Restore S.proxy = proxy0_hi so sync compose_slot / legacy copy_edit_proxy matches ORIGINAL input frame!
        S.proxy.swap(proxy0_hi);
        if (can_swap_hist && (temporal_strength > 0.001f || !has_prev_)) {
            prev_published_.reset();
            edit_hist_in_slot_ = true;
            proxy_hist_in_slot_ = true;
            has_prev_ = true;
        }
    }

    // Fast (~0.06 ms) global camera-pan estimator via 1D row/col luma-gradient projection correlation.
    // Finds integer grid shift (dx, dy) such that edit_proxy(x - dx, y - dy) ~= cur_proxy(x, y).
    void estimate_global_shift(const std::vector<float>& edit_proxy,
                               const std::vector<float>& cur_proxy,
                               int& out_dx, int& out_dy) const {
        out_dx = 0; out_dy = 0;
        const size_t need = size_t(grid_h_) * size_t(grid_w_) * 3;
        if (edit_proxy.size() != need || cur_proxy.size() != need) return;
        estimate_shift_data(edit_proxy.data(), cur_proxy.data(), out_dx, out_dy, false);
    }

    // Match the immutable published edit with the frame about to be displayed.
    // This is independent of filtering the producer's previous neural output.
    bool align_display(const std::vector<float>& edit_proxy, ProxyView current,
                       int& dx, int& dy, bool local = false, pan::Mode policy=pan::Mode::Off,
                       bool* recovered=nullptr, float* weight=nullptr,
                       float* out_sub_dx=nullptr, float* out_sub_dy=nullptr) const {
        if (weight) *weight=1.f;
        if (recovered) *recovered=false;
        if (out_sub_dx) *out_sub_dx=0.f;
        if (out_sub_dy) *out_sub_dy=0.f;
        dx = dy = 0;
        const size_t need = size_t(grid_h_) * size_t(grid_w_) * 3;
        if (edit_proxy.size() != need || current.size() != need) return !local && !temporal_reprojection_;
        return estimate_shift_data(edit_proxy.data(), current.data(), dx, dy, local || temporal_reprojection_,
                                   local ? policy : pan::Mode::Off, recovered, weight, out_sub_dx, out_sub_dy);
    }

    // Return false on a hard cut. Match previous RGB to current RGB.
    bool estimate_shift_data(const float* edit_proxy, const float* cur_proxy,
                             int& out_dx, int& out_dy, bool history,
                             pan::Mode policy=pan::Mode::Off, bool* recovered=nullptr, float* weight=nullptr,
                             float* out_sub_dx=nullptr, float* out_sub_dy=nullptr) const {
        if (out_sub_dx) *out_sub_dx = 0.f;
        if (out_sub_dy) *out_sub_dy = 0.f;

        const int y_beg = grid_h_ / 8, y_end = grid_h_ - grid_h_ / 8;
        const int x_beg = grid_w_ / 8, x_end = grid_w_ - grid_w_ / 8;
        // 2D sparse verification (ensure global shift genuinely reduces 2D RGB SAD!)
        const int samples = std::max(0, (x_end - x_beg - 48 + 7) / 8) *
                            std::max(0, (y_end - y_beg - 32 + 7) / 8);
        auto sad2d = [&](int sdx, int sdy, float bound = 1e9f) -> float {
            if (!samples) return 1e9f;
            float acc = 0.0f;
            const float limit = bound * float(samples);
            for (int y = y_beg + 16; y < y_end - 16; y += 8) {
                const int sy = std::clamp(y - sdy, 0, grid_h_ - 1);
                const float* pa = edit_proxy + size_t(sy) * grid_w_ * 3;
                const float* pb = cur_proxy + size_t(y) * grid_w_ * 3;
                for (int x = x_beg + 24; x < x_end - 24; x += 8) {
                    const int sx = std::clamp(x - sdx, 0, grid_w_ - 1);
                    acc += std::fabs(pa[sx * 3 + 0] - pb[x * 3 + 0]) +
                           std::fabs(pa[sx * 3 + 1] - pb[x * 3 + 1]) +
                           std::fabs(pa[sx * 3 + 2] - pb[x * 3 + 2]);
                }
                // Remaining terms are nonnegative. Check the original division
                // before pruning to preserve its rounding at ties.
                if (acc >= limit && acc / float(samples) >= bound) return bound;
            }
            return acc / float(samples);
        };
        const float original = history ? sad2d(0, 0) : 0.0f;
        if (history && (original < 0.003f || original >= 1e9f)) return true;

        // Pack the stride-two profiles contiguously. Deinterleave eight input
        // pixels with NEON but keep the original FP32 row reduction order.
        const int nx = (x_end - x_beg + 1) / 2, ny = (y_end - y_beg + 1) / 2;
        alignas(16) float scratch[4 * 512];
        std::vector<float> extra;
        if (nx + ny > 1024) extra.resize(2 * (nx + ny));
        float* col_a = extra.empty() ? scratch : extra.data();
        float* col_b = col_a + nx;
        float* row_a = col_b + nx;
        float* row_b = row_a + ny;
        std::fill_n(col_a, 2 * nx, 0.f);
        auto luma4 = [](const float* p) {
            const auto a = vld3q_f32(p), b = vld3q_f32(p + 12);
            const auto red = vuzp1q_f32(a.val[0], b.val[0]);
            const auto green = vuzp1q_f32(a.val[1], b.val[1]);
            const auto blue = vuzp1q_f32(a.val[2], b.val[2]);
            return vaddq_f32(vaddq_f32(vmulq_n_f32(red, .25f), vmulq_n_f32(green, .5f)),
                             vmulq_n_f32(blue, .25f));
        };
        auto accumulate4 = [](float sum, float32x4_t v) {
            return (((sum + v[0]) + v[1]) + v[2]) + v[3];
        };
        for (int j = 0; j < ny; ++j) {
            const size_t start = (size_t(y_beg + 2*j) * grid_w_ + x_beg) * 3;
            const float* pa = edit_proxy + start;
            const float* pb = cur_proxy + start;
            float ra = 0.f, rb = 0.f;
            int i = 0;
            for (; i + 4 <= nx && x_beg + 2*i + 8 <= grid_w_; i += 4) {
                const auto la = luma4(pa + 6*i), lb = luma4(pb + 6*i);
                vst1q_f32(col_a+i, vaddq_f32(vld1q_f32(col_a+i), la));
                vst1q_f32(col_b+i, vaddq_f32(vld1q_f32(col_b+i), lb));
                ra = accumulate4(ra, la);
                rb = accumulate4(rb, lb);
            }
            for (; i < nx; ++i) {
                const float la = .25f*pa[6*i] + .5f*pa[6*i+1] + .25f*pa[6*i+2];
                const float lb = .25f*pb[6*i] + .5f*pb[6*i+1] + .25f*pb[6*i+2];
                col_a[i] += la; col_b[i] += lb;
                ra += la; rb += lb;
            }
            row_a[j] = ra; row_b[j] = rb;
        }
        // High-pass (1st difference) so illumination changes don't bias shift matching
        auto best_1d = [](const float* a, const float* b,
                          int beg, int end, int step, int max_s) -> int {
            auto score = [&](int s) -> float {
                float sad = 0.0f;
                int cnt = 0;
                for (int i = beg + max_s + step; i < end - max_s - step; i += step) {
                    const int j = i - s;
                    const float ga = a[j] - a[j - step];
                    const float gb = b[i] - b[i - step];
                    sad += std::fabs(ga - gb);
                    ++cnt;
                }
                return cnt > 0 ? sad / float(cnt) : 1e9f;
            };
            const float s0 = score(0);
            float best = s0;
            int best_s = 0;
            for (int s = -max_s; s <= max_s; s += step) {
                if (s == 0) continue;
                const float sc = score(s);
                if (sc < best) { best = sc; best_s = s; }
            }
            // Require clear >= 15% improvement over zero shift to avoid jitter on static frames
            return (best < s0 * 0.85f) ? best_s : 0;
        };
        const int dx = 2 * best_1d(col_a, col_b, 0, nx, 1, 12);
        const int dy = 2 * best_1d(row_a, row_b, 0, ny, 1, 8);
        if (!history && dx == 0 && dy == 0) return true;

        if (history) {
            // Coarse profiles have a 2-pixel stride. Refine in proxy pixels,
            // rejecting cuts and weak matches before the per-pixel RGB gate.
            // Scale the wide 1D pan search envelope with grid resolution while
            // keeping every sad2d sample strictly in-bounds (no border clamping).
            const int max_dx = (nx >= 48) ? std::min(2 * std::clamp(nx / 4, 12, 52), std::max(24, x_beg + 24)) : 24;
            const int max_dy = (ny >= 36) ? std::min(2 * std::clamp(ny / 4, 8, 30), std::max(16, y_beg + 16)) : 16;
            float best = original;
            int bx = 0, by = 0;
            auto refine_around = [&](int cx, int cy) {
                for (int y = cy - 1; y <= cy + 1; ++y) {
                    for (int x = cx - 1; x <= cx + 1; ++x) {
                        if ((!x && !y) || std::abs(x) > max_dx || std::abs(y) > max_dy) continue;
                        const float cost = sad2d(x, y, best);
                        if (cost < best) { best = cost; bx = x; by = y; }
                    }
                }
            };
            refine_around(dx, dy);
            if (max_dx > 24 || max_dy > 16) {
                const int dx_w = 2 * best_1d(col_a, col_b, 0, nx, 1, max_dx / 2);
                const int dy_w = 2 * best_1d(row_a, row_b, 0, ny, 1, max_dy / 2);
                if ((dx_w || dy_w) && (dx_w != dx || dy_w != dy)) {
                    refine_around(dx_w, dy_w);
                }
                if (std::abs(bx) > 16 && best >= 0.04f) {
                    // Large horizontal pans shift columns out of row_a/row_b and can bias 1D peaks
                    // by several cells on 3D perspective turns; refine y and x around (bx, by).
                    const int cy = by;
                    for (int y = std::max(-max_dy, cy - 8); y <= std::min(max_dy, cy + 8); ++y) {
                        if (y == by) continue;
                        const float cost = sad2d(bx, y, best);
                        if (cost < best) { best = cost; by = y; }
                    }
                    const int cx = bx;
                    for (int x = std::max(-max_dx, cx - 10); x <= std::min(max_dx, cx + 10); ++x) {
                        if (x == bx) continue;
                        const float cost = sad2d(x, by, best);
                        if (cost < best) { best = cost; bx = x; }
                    }
                    refine_around(bx, by);
                }
            }
            // Odd pans on fine detail can defeat stride-two profiles. Try the
            // small search first. A wider search requires twice the accuracy.
            // The grid size checks keep all eight landmarks inside the image.
            const float threshold = std::min(0.06f, original * 0.50f);
            auto shortlist = [&](bool wide, float gate) {
                const int xmax = wide ? 24 : 8, ymax = wide ? 16 : 6;
                int samples_at[8];
                for (int k = 0; k < 8; ++k) {
                    const int row = wide ? (k * 5 + 2) % 8 : (k * 3) % 8;
                    const int px = grid_w_ * (2 * k + 3) / 20;
                    const int py = grid_h_ * (2 * row + 3) / 20;
                    samples_at[k] = (py * grid_w_ + px) * 3;
                }
                float limit = 8.0f * gate;
                int tx = 0, ty = 0;
                for (int y = -ymax; y <= ymax && limit > 0; ++y) {
                    for (int x = -xmax; x <= xmax && limit > 0; ++x) {
                        if (wide ? (std::abs(x) <= 8 && std::abs(y) <= 6) : (!x && !y)) continue;
                        const int offset = (y * grid_w_ + x) * 3;
                        float cost = 0.f;
                        for (int k = 0; k < 8 && cost < limit; ++k) {
                            const float* a = edit_proxy + (samples_at[k] - offset);
                            const float* b = cur_proxy + samples_at[k];
                            cost += std::fabs(a[0]-b[0]) + std::fabs(a[1]-b[1]) + std::fabs(a[2]-b[2]);
                        }
                        if (cost < limit) { limit = cost; tx = x; ty = y; }
                    }
                }
                if (tx || ty) {
                    // A landmark match alone is never sufficient. Preserve the
                    // original cut decision for small, uncertain translations.
                    const float bound = wide ? gate : best;
                    const float cost = sad2d(tx, ty, bound);
                    if (cost < bound) { best = cost; bx = tx; by = ty; }
                }
            };
            if (best >= threshold && grid_w_ >= 96 && grid_h_ >= 64)
                shortlist(false, threshold);
            if (best >= threshold && grid_w_ >= 192 && grid_h_ >= 128)
                shortlist(true, threshold * 0.5f);
            if (best>=.20f && policy!=pan::Mode::Off) {
                const auto match=pan::search(policy,grid_w_,grid_h_,edit_proxy,cur_proxy,original,sad2d);
                if (match.weight>0) {
                    out_dx=match.x; out_dy=match.y;
                    if (recovered) *recovered=true;
                    if (weight) *weight=match.weight;
                    return true;
                }
            }
            // Quadrant-verified large-pan recovery: on fast 3D turns (e.g. 640x360 A640 at 80ms),
            // foreground/HUD parallax can leave global unclipped L1 SAD in [0.20, 0.34) even when
            // the camera pan drops SAD by 40-50% across 3-4 quadrants with strong inlier agreement.
            if (best >= 0.20f && best < 0.34f && (bx || by) && best < original * 0.65f) {
                const int y0 = y_beg + 16, y1 = y_end - 16;
                const int x0 = x_beg + 24, x1 = x_end - 24;
                const int mid_y = (y0 + y1) / 2, mid_x = (x0 + x1) / 2;
                float q_sh[4]{}, q_or[4]{};
                int q_n[4]{}, total_n = 0, hits = 0;
                for (int y = y0; y < y1; y += 8) {
                    const int sy = std::clamp(y - by, 0, grid_h_ - 1);
                    const float* pa = edit_proxy + size_t(sy) * grid_w_ * 3;
                    const float* pa0 = edit_proxy + size_t(y) * grid_w_ * 3;
                    const float* pb = cur_proxy + size_t(y) * grid_w_ * 3;
                    const int qy = (y >= mid_y) ? 2 : 0;
                    for (int x = x0; x < x1; x += 8) {
                        const int sx = std::clamp(x - bx, 0, grid_w_ - 1);
                        const float ds = std::fabs(pa[sx * 3 + 0] - pb[x * 3 + 0]) +
                                         std::fabs(pa[sx * 3 + 1] - pb[x * 3 + 1]) +
                                         std::fabs(pa[sx * 3 + 2] - pb[x * 3 + 2]);
                        const float d0 = std::fabs(pa0[x * 3 + 0] - pb[x * 3 + 0]) +
                                         std::fabs(pa0[x * 3 + 1] - pb[x * 3 + 1]) +
                                         std::fabs(pa0[x * 3 + 2] - pb[x * 3 + 2]);
                        const int q = qy + ((x >= mid_x) ? 1 : 0);
                        q_sh[q] += ds;
                        q_or[q] += d0;
                        ++q_n[q];
                        ++total_n;
                        if (ds < 0.20f) ++hits;
                    }
                }
                int q_wins = 0;
                for (int q = 0; q < 4; ++q) {
                    if (q_n[q] > 0) {
                        const float ms = q_sh[q] / float(q_n[q]);
                        const float m0 = q_or[q] / float(q_n[q]);
                        if (ms < 0.72f * m0 && ms < 0.36f) ++q_wins;
                    }
                }
                if (total_n > 0 &&
                    ((q_wins >= 3 && hits * 100 >= total_n * 45) ||
                     (q_wins >= 2 && best < original * 0.62f && hits * 100 >= total_n * 52))) {
                    out_dx = bx;
                    out_dy = by;
                    if (recovered) *recovered = true;
                    if (weight) *weight = std::clamp(1.0f - (best - 0.20f) * 0.65f, 0.88f, 1.0f);
                    return true;
                }
            }
            const float apply_threshold = std::min(0.20f, original * 0.72f);
            if (best < threshold || (best < apply_threshold && (bx || by))) {
                out_dx = bx;
                out_dy = by;
            }
            // Single-pass global sub-cell parabolic refinement (<0.005 ms): tracks smooth
            // camera pans at ~1 screen-pixel precision without valley-hop jitter.
            if ((out_sub_dx || out_sub_dy) && !foveated_grid_ && best < 0.14f) {
                const float c0 = (out_dx == bx && out_dy == by && (out_dx || out_dy)) ? best : sad2d(out_dx, out_dy);
                if (out_sub_dx) {
                    const float cl = sad2d(out_dx - 1, out_dy);
                    const float cr = sad2d(out_dx + 1, out_dy);
                    const float curv = cl + cr - 2.0f * c0;
                    if (cl >= c0 && cr >= c0 && curv >= 0.004f) {
                        const float sx = std::clamp(0.5f * (cl - cr) / curv, -0.48f, 0.48f);
                        *out_sub_dx = (std::fabs(sx) >= 0.05f) ? sx : 0.0f;
                    }
                }
                if (out_sub_dy) {
                    const float cu = sad2d(out_dx, out_dy - 1);
                    const float cd = sad2d(out_dx, out_dy + 1);
                    const float curv = cu + cd - 2.0f * c0;
                    if (cu >= c0 && cd >= c0 && curv >= 0.004f) {
                        const float sy = std::clamp(0.5f * (cu - cd) / curv, -0.48f, 0.48f);
                        *out_sub_dy = (std::fabs(sy) >= 0.05f) ? sy : 0.0f;
                    }
                }
            }
            // Even the best match differs substantially across the image.
            // Suppress stale edits on hard cuts, including coincidentally
            // similar pixels that would otherwise pass the local gate.
            if (out_dx == 0 && out_dy == 0) return original < 0.20f;
            return best < 0.20f;
        }
        if (sad2d(dx, dy) < sad2d(0, 0) * 0.88f) {
            out_dx = dx;
            out_dy = dy;
        }
        return true;
    }

    // Options for true two-band Async CPU composition (distinct from zero-lag Sync):
    // mismatched / parallax / pan-border / ambient-only pixels cross-fade into a smooth
    // L2-cached quarter-res low-pass ambient field instead of stamping sharp stale ghosts.
    using AsyncComposeOpts = universal_teacher::AsyncComposeOpts;

    // 4. Display thread composes any (edit_grid, edit_proxy) onto fresh WGC BGRA8 with pan alignment + RGB surface-match gating!
    void compose_edit(const std::vector<float>& edit_grid, const std::vector<float>& edit_proxy,
                      const uint8_t* src_bgra, int src_pitch,
                      uint8_t* dst_bgra, int dst_pitch,
                      float strength_scale, float boost, bool edge_aware_jbu,
                      int shift_dx, int shift_dy,
                      returnal_fast::ThreadPool& pool, int split_x = 0,
                      const overlay_extras::OverlayPostView* post_view = nullptr,
                      bool accept_edit = true, const LocalMotion* motion = nullptr,
                      float sub_dx = 0.0f, float sub_dy = 0.0f,
                      AsyncComposeOpts async_opts = {}) const {
        if (!accept_edit) {
            reset_async_display_history();
            // No old-scene pixels, including in the loupe or comparison snapshot.
            const int bytes = src_w_ * 4;
            pool.parallel_for([&](int band, int bands) {
                for (int y = src_h_ * band / bands; y < src_h_ * (band + 1) / bands; ++y)
                    std::memcpy(dst_bgra + size_t(y) * dst_pitch, src_bgra + size_t(y) * src_pitch, bytes);
            });
            return;
        }
        compose_arrays(edit_grid.data(), edit_proxy.data(), src_bgra, src_pitch, dst_bgra, dst_pitch,
                       strength_scale, boost, edge_aware_jbu, shift_dx, shift_dy, pool, split_x, post_view, motion,
                       sub_dx, sub_dy, async_opts);
    }

    void compose_edit_rgba16f(const std::vector<float>& edit_grid, const std::vector<float>& edit_proxy,
                              const uint8_t* src_f16, int src_pitch,
                              uint8_t* dst_f16, int dst_pitch,
                              float strength_scale, float boost, bool edge_aware_jbu,
                              int shift_dx, int shift_dy,
                              hexen_hdr::HdrSurfaceParams hdr,
                              returnal_fast::ThreadPool& pool, int split_x = 0,
                              const overlay_extras::OverlayPostView* post_view = nullptr,
                              bool accept_edit = true, const LocalMotion* motion = nullptr,
                              float sub_dx = 0.0f, float sub_dy = 0.0f,
                              AsyncComposeOpts async_opts = {}) const {
        if (!accept_edit) {
            reset_async_display_history();
            pool.parallel_for([&](int band, int bands) {
                for (int y = src_h_ * band / bands; y < src_h_ * (band + 1) / bands; ++y) {
                    overlay_extras::OverlayPostView::copy_raw_opaque_span_rgba16f(
                        src_f16 + size_t(y) * size_t(src_pitch),
                        dst_f16 + size_t(y) * size_t(dst_pitch), 0, src_w_);
                }
            });
            return;
        }
        compose_arrays_rgba16f(edit_grid.data(), edit_proxy.data(), src_f16, src_pitch, dst_f16, dst_pitch,
                               strength_scale, boost, edge_aware_jbu, shift_dx, shift_dy, hdr, pool, split_x,
                               post_view, motion, sub_dx, sub_dy, async_opts);
    }

    void compose_slot_rgba16f(const Slot& S, const uint8_t* src_f16, int src_pitch,
                              uint8_t* dst_f16, int dst_pitch,
                              float strength_scale, float boost, bool edge_aware_jbu,
                              hexen_hdr::HdrSurfaceParams hdr,
                              returnal_fast::ThreadPool& pool, int split_x = 0,
                              const overlay_extras::OverlayPostView* post_view = nullptr) const {
        compose_arrays_rgba16f(S.edit_grid.data(), S.proxy.data(), src_f16, src_pitch, dst_f16, dst_pitch,
                               strength_scale, boost, edge_aware_jbu, 0, 0, hdr, pool, split_x, post_view);
    }

    // Slot-explicit front end (Pure-Hexagon: tiny ~0.3 ms lift only; Hybrid: b00..b02 + down0)
    void run_front_into(Slot& S, const uint8_t* src_bgra, int w, int h, int pitch,
                        uint16_t* dst_npu_u16, returnal_fast::ThreadPool& pool) {
        configure(w, h);
        ensure_scratches(pool.size());
        promote_slot_proxy_to_history(S);
        downsample_proxy(src_bgra, pitch, S.proxy, pool);
        run_front_core(S, dst_npu_u16, pool);
    }

    void run_front_core(Slot& S, uint16_t* dst_npu_u16, returnal_fast::ThreadPool& pool) {
        run_front_core_ptr(S, S.proxy.data(), dst_npu_u16, pool);
    }

    void conditioned_front(Slot& S,const std::vector<float>& source,const std::vector<float>& input,
                           uint16_t* dst,returnal_fast::ThreadPool& pool,neural::Pass& pass) {
        const auto* history=pass.prepare(*this,source,input,pool);
        const double start=neural::clock_ms();
        if(history) run_front_core_ptr<true>(S,input.data(),dst,pool,history);
        else run_front_core_ptr(S,input.data(),dst,pool);
        pass.cost.lift=neural::clock_ms()-start;
    }

    template<bool Conditioned=false>
    void run_front_core_ptr(Slot& S, const float* proxy_ptr, uint16_t* dst_npu_u16,
                            returnal_fast::ThreadPool& pool,const float* history=nullptr) {

        if (is_pure_) {
            // Pure-Hexagon front end: reflect_pad + clean reset lanes (no unwarped ghost history!) + 16->32 lift + U16 quant
            const float inv_sc = 1.0f / W_.in_scale;
            const float zp = float(W_.in_zp);
            const bool custom_wp = has_custom_white_point();
            const float inv_wp = 1.0f / white_point_scale_;
            const bool custom_cond = has_custom_conditioning();
            const __fp16 k_style = (__fp16)nr_style_;
            const __fp16 k_tone = (__fp16)nr_tone_;
            const __fp16 k_struct = (__fp16)nr_structure_;
            if (fast_npu_lift_ && (field_w_ % 4 == 0)) {
                // Candidate E6: Register-direct 4-pixel x 8-channel pure-Hexagon 16->32 lift + U16 quantizer.
                // Zero stack round-trip (no f16[64*16]/x32[64*32]), zero register spills (<=16 NEON regs),
                // skips exact 0.0 lanes (k=10,15), and preserves bit-exact IEEE-754 FP16 FMA order -> 0 differing U16 codes!
                const __fp16* __restrict__ wl = W_.lift;
                pool.parallel_for([&](int band, int bands) {
                    const int y0 = (field_h_ * band) / bands;
                    const int y1 = (field_h_ * (band + 1)) / bands;
                    const float32x4_t visc = vdupq_n_f32(inv_sc), vzp = vdupq_n_f32(zp);
                    const float32x4_t v_half = vdupq_n_f32(0.5f), v_0125 = vdupq_n_f32(0.125f);
                    const float32x4_t v_zero = vdupq_n_f32(0.0f), v_one = vdupq_n_f32(1.0f);
                    const float32x4_t v_inv_wp = vdupq_n_f32(inv_wp);
                    const float16x8_t v_style_h = vdupq_n_f16(k_style);
                    const float16x8_t v_tone_h = vdupq_n_f16(k_tone);
                    const float16x8_t v_struct_h = vdupq_n_f16(k_struct);
                    auto run_rows = [&](auto wp_tag) {
                        constexpr bool CWp = decltype(wp_tag)::value;
                        auto norm_center = [&](float32x4_t v) {
                            if constexpr (CWp) v = vminq_f32(vmaxq_f32(vmulq_f32(v, v_inv_wp), v_zero), v_one);
                            return vcvt_f16_f32(vmulq_f32(vsubq_f32(v, v_half), v_0125));
                        };
                        for (int y = y0; y < y1; ++y) {
                            const int ry = (y < grid_h_) ? y : reflect_index(y, grid_h_);
                            const float* prow = proxy_ptr + size_t(ry) * grid_w_ * 3;
                            const __fp16* nrow = noise_.data() + size_t(y) * field_w_ * 3;
                            uint16_t* qrow = dst_npu_u16 + size_t(y) * field_w_ * 32;
                            for (int x = 0; x < field_w_; x += 4) {
                                float16x4_t vcr, vcg, vcb;
                                if (x + 4 <= grid_w_) {
                                    const float32x4x3_t prgb = vld3q_f32(prow + x * 3);
                                    vcr = norm_center(prgb.val[0]);
                                    vcg = norm_center(prgb.val[1]);
                                    vcb = norm_center(prgb.val[2]);
                                } else {
                                    __fp16 cr4[4], cg4[4], cb4[4];
                                    for (int i = 0; i < 4; ++i) {
                                        const int rx = reflect_index(x + i, grid_w_);
                                        const float* rp = prow + rx * 3;
                                        const float r0 = CWp ? std::clamp(rp[0] * inv_wp, 0.0f, 1.0f) : rp[0];
                                        const float g0 = CWp ? std::clamp(rp[1] * inv_wp, 0.0f, 1.0f) : rp[1];
                                        const float b0 = CWp ? std::clamp(rp[2] * inv_wp, 0.0f, 1.0f) : rp[2];
                                        cr4[i] = (__fp16)((r0 - 0.5f) * 0.125f);
                                        cg4[i] = (__fp16)((g0 - 0.5f) * 0.125f);
                                        cb4[i] = (__fp16)((b0 - 0.5f) * 0.125f);
                                    }
                                    vcr = vld1_f16(cr4);
                                    vcg = vld1_f16(cg4);
                                    vcb = vld1_f16(cb4);
                                }
                                float16x4_t hr=vcr,hg=vcg,hb=vcb;
                                if constexpr(Conditioned) {
                                    const auto* hp=history+size_t(ry)*grid_w_*3;
                                    float reflected[12];
                                    if(x+4>grid_w_) {
                                        for(int i=0;i<4;++i)
                                            std::memcpy(reflected+i*3,hp+reflect_index(x+i,grid_w_)*3,12);
                                        hp=reflected;
                                    } else hp+=x*3;
                                    const auto rgb=vld3q_f32(hp);
                                    hr=norm_center(rgb.val[0]); hg=norm_center(rgb.val[1]); hb=norm_center(rgb.val[2]);
                                }
                                lift_pure_4px_neon(wl, nrow + x * 3, vcr, vcg, vcb, hr, hg, hb,
                                                   qrow + x * 32, visc, vzp, custom_cond,
                                                   v_style_h, v_tone_h, v_struct_h);
                            }
                        }
                    };
                    if (custom_wp) run_rows(std::true_type{});
                    else run_rows(std::false_type{});
                });
                return;
            }
            pool.parallel_for([&](int band, int bands) {
                const int y0 = (field_h_ * band) / bands;
                const int y1 = (field_h_ * (band + 1)) / bands;
                alignas(64) __fp16 f16[64 * 16];
                alignas(64) __fp16 x32[64 * 32];
                float32x4_t visc = vdupq_n_f32(inv_sc), vzp = vdupq_n_f32(zp);
                float32x4_t v0 = vdupq_n_f32(0.0f), v65535 = vdupq_n_f32(65535.0f);
                for (int y = y0; y < y1; ++y) {
                    const int ry = reflect_index(y, grid_h_);
                    for (int xbase = 0; xbase < field_w_; xbase += 64) {
                        const int cnt = std::min(64, field_w_ - xbase);
                        for (int c = 0; c < cnt; ++c) {
                            const int rx = reflect_index(xbase + c, grid_w_);
                            __fp16* fp = f16 + c * 16;
                            const __fp16* np = noise_.data() + (size_t(y) * field_w_ + (xbase + c)) * 3;
                            const size_t pix_off = (size_t(ry) * grid_w_ + rx) * 3;
                            const float* rp = proxy_ptr + pix_off;
                            fp[0] = np[0]; fp[1] = np[1]; fp[2] = np[2];
                            fp[3] = (__fp16)1.0f;
                            const float r0 = custom_wp ? std::clamp(rp[0] * inv_wp, 0.0f, 1.0f) : rp[0];
                            const float g0 = custom_wp ? std::clamp(rp[1] * inv_wp, 0.0f, 1.0f) : rp[1];
                            const float b0 = custom_wp ? std::clamp(rp[2] * inv_wp, 0.0f, 1.0f) : rp[2];
                            const __fp16 cr = (__fp16)((r0 - 0.5f) * 0.125f);
                            const __fp16 cg = (__fp16)((g0 - 0.5f) * 0.125f);
                            const __fp16 cb = (__fp16)((b0 - 0.5f) * 0.125f);
                            fp[4] = cr; fp[5] = cg; fp[6] = cb;
                            if constexpr(Conditioned) {
                                const auto* hp=history+3*(size_t(ry)*grid_w_+rx);
                                for(int j=0;j<3;++j) {
                                    const float hv = custom_wp ? std::clamp(hp[j] * inv_wp, 0.0f, 1.0f) : hp[j];
                                    fp[7+j]=__fp16((hv-.5f)*.125f);
                                }
                            } else { fp[7] = cr; fp[8] = cg; fp[9] = cb; }
                            fp[10] = k_style;
                            fp[11] = k_tone; fp[12] = k_struct;
                            fp[13] = (__fp16)-1.0f; fp[14] = (__fp16)-1.0f;
                            fp[15] = (__fp16)0.0f;
                        }
                        gemm_fp16_4x32(f16, W_.lift, x32, cnt, 16, 32);
                        uint16_t* qdst = dst_npu_u16 + (size_t(y) * field_w_ + xbase) * 32;
                        for (int i = 0; i < cnt * 32; i += 8) {
                            float16x8_t h8 = vld1q_f16(x32 + i);
                            float32x4_t f0 = vminq_f32(vmaxq_f32(vrndnq_f32(vfmaq_f32(vzp, vcvt_f32_f16(vget_low_f16(h8)), visc)), v0), v65535);
                            float32x4_t f1 = vminq_f32(vmaxq_f32(vrndnq_f32(vfmaq_f32(vzp, vcvt_f32_f16(vget_high_f16(h8)), visc)), v0), v65535);
                            vst1q_u16(qdst + i, vcombine_u16(vqmovn_u32(vcvtq_u32_f32(f0)), vqmovn_u32(vcvtq_u32_f32(f1))));
                        }
                    }
                }
            });
            return;
        }

        // Hybrid front end: lift (clean reset lanes 7..9) + b00 + pool0 + b01 + b02 + pool1 + down0
        const int half_h = field_h_ / 2;
        const int half_w = field_w_ / 2;
        run_blk32_ph0(pool, nullptr, proxy_ptr, nullptr, nullptr,
                      noise_.data(), W_.lift,
                      S.adapter.data(), buf_half_a_.data(), W_.b00, field_h_, field_w_);
        run_blk32_ph0(pool, buf_half_a_.data(), nullptr, nullptr, nullptr, nullptr, nullptr,
                      buf_half_b_.data(), nullptr, W_.b01, half_h, half_w);
        run_blk32_shifted(pool, buf_half_b_.data(), S.skip0.data(), W_.b02, half_h, half_w, 4, 4);

        const float inv_sc = 1.0f / W_.in_scale;
        const float zp = float(W_.in_zp);
        std::atomic<int> next_r{0};
        pool.parallel_for([&](int, int) {
            std::vector<__fp16> p_row(size_t(core_w_) * 32);
            std::vector<__fp16> d_row(size_t(core_w_) * 64);
            float16x8_t vq = vdupq_n_f16((__fp16)0.25f);
            float32x4_t visc = vdupq_n_f32(inv_sc), vzp = vdupq_n_f32(zp);
            float32x4_t v0 = vdupq_n_f32(0.0f), v65535 = vdupq_n_f32(65535.0f);
            for (;;) {
                const int r0 = next_r.fetch_add(4, std::memory_order_relaxed);
                if (r0 >= core_h_) break;
                const int r1 = std::min(core_h_, r0 + 4);
                for (int r = r0; r < r1; ++r) {
                    const __fp16* s0 = S.skip0.data() + (size_t(r * 2 + 0) * half_w) * 32;
                    const __fp16* s1 = S.skip0.data() + (size_t(r * 2 + 1) * half_w) * 32;
                    for (int c = 0; c < core_w_; ++c) {
                        const __fp16* a0 = s0 + (c * 2 + 0) * 32, *a1 = s0 + (c * 2 + 1) * 32;
                        const __fp16* b0 = s1 + (c * 2 + 0) * 32, *b1 = s1 + (c * 2 + 1) * 32;
                        __fp16* pd = p_row.data() + c * 32;
                        for (int d = 0; d < 32; d += 8) {
                            float16x8_t sum = vaddq_f16(vaddq_f16(vld1q_f16(a0 + d), vld1q_f16(a1 + d)),
                                                        vaddq_f16(vld1q_f16(b0 + d), vld1q_f16(b1 + d)));
                            vst1q_f16(pd + d, vmulq_f16(sum, vq));
                        }
                    }
                    gemm_fp16_4x32(p_row.data(), W_.down0, d_row.data(), core_w_, 32, 64);
                    uint16_t* qdst = dst_npu_u16 + (size_t(r) * core_w_) * 64;
                    for (int i = 0; i < core_w_ * 64; i += 8) {
                        float16x8_t h8 = vld1q_f16(d_row.data() + i);
                        float32x4_t f0 = vminq_f32(vmaxq_f32(vrndnq_f32(vfmaq_f32(vzp, vcvt_f32_f16(vget_low_f16(h8)), visc)), v0), v65535);
                        float32x4_t f1 = vminq_f32(vmaxq_f32(vrndnq_f32(vfmaq_f32(vzp, vcvt_f32_f16(vget_high_f16(h8)), visc)), v0), v65535);
                        vst1q_u16(qdst + i, vcombine_u16(vqmovn_u32(vcvtq_u32_f32(f0)), vqmovn_u32(vcvtq_u32_f32(f1))));
                    }
                }
            }
        });
    }

    void run_back_into(Slot& S, const uint16_t* src_npu_u16, float temporal_strength,
                       std::vector<float>& dst_edit, returnal_fast::ThreadPool& pool) {
        if (is_pure_) {
            decode_total_edit_into(S.proxy.data(), S.proxy, src_npu_u16, temporal_strength,
                                   dst_edit, pool, false, nullptr);
            return;
        }
        run_back_from(S, src_npu_u16, temporal_strength, pool);
        dst_edit = S.edit_grid;
    }

    void run_back_from(Slot& S, const uint16_t* src_npu_u16, float temporal_strength,
                       returnal_fast::ThreadPool& pool,
                       __fp16* dst_fp16_rgba = nullptr,
                       bool* out_fp16_written = nullptr) {
        if (out_fp16_written) *out_fp16_written = false;
        ensure_scratches(pool.size());
        const bool use_temp = has_prev_ && (temporal_strength > 0.001f);
        const float max_alpha = std::clamp(temporal_strength, 0.0f, 0.85f);

        if (is_pure_) {
            promote_slot_edit_to_history(S);
            // Pure-Hexagon back end: 8-wide NEON dequant head_c -> signed edit_grid + strict static-pixel gate (~0.06 ms @ 384x224!)
            decode_pure_u16_neon(src_npu_u16, S.proxy.data(), S.proxy.data(),
                                 active_prev_proxy(), active_prev_edit(), S.edit_grid.data(),
                                 use_temp, max_alpha, pool, dst_fp16_rgba);
            if (out_fp16_written && dst_fp16_rgba) *out_fp16_written = true;
            if (temporal_strength > 0.001f || !has_prev_) {
                if (slots_.size() == 1 && &S == &slots_[0] &&
                    S.edit_grid.size() == prev_edit_.size() &&
                    S.proxy.size() == prev_proxy_.size()) {
                    prev_published_.reset();
                    edit_hist_in_slot_ = true;
                    proxy_hist_in_slot_ = true;
                    has_prev_ = true;
                } else {
                    save_history(S.edit_grid,S.proxy,pool);
                }
            }
            return;
        }
        promote_slot_edit_to_history(S);
        materialize_slot_proxy_history(S);

        // Hybrid back end: dequant -> up28 + merge -> b28 -> b29 -> merge30 -> b30 -> head
        const int half_h = field_h_ / 2;
        const int half_w = field_w_ / 2;
        const float sc = W_.out_scale;
        const float zp = float(W_.out_zp);
        std::atomic<int> next_r{0};
        pool.parallel_for([&](int, int) {
            std::vector<__fp16> b_row(size_t(core_w_) * 64);
            std::vector<__fp16> u_row(size_t(core_w_) * 32);
            float32x4_t vsc = vdupq_n_f32(sc), vzp = vdupq_n_f32(zp);
            float16x8_t m0 = vld1q_f16(W_.up28_sc + 0), m1 = vld1q_f16(W_.up28_sc + 8);
            float16x8_t m2 = vld1q_f16(W_.up28_sc + 16), m3 = vld1q_f16(W_.up28_sc + 24);
            for (;;) {
                const int r0 = next_r.fetch_add(4, std::memory_order_relaxed);
                if (r0 >= core_h_) break;
                const int r1 = std::min(core_h_, r0 + 4);
                for (int r = r0; r < r1; ++r) {
                    const uint16_t* qsrc = src_npu_u16 + (size_t(r) * core_w_) * 64;
                    for (int i = 0; i < core_w_ * 64; i += 8) {
                        uint16x8_t u8 = vld1q_u16(qsrc + i);
                        float32x4_t f0 = vmulq_f32(vsubq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(u8))), vzp), vsc);
                        float32x4_t f1 = vmulq_f32(vsubq_f32(vcvtq_f32_u32(vmovl_u16(vget_high_u16(u8))), vzp), vsc);
                        vst1q_f16(b_row.data() + i, vcombine_f16(vcvt_f16_f32(f0), vcvt_f16_f32(f1)));
                    }
                    gemm_fp16_4x32(b_row.data(), W_.up28, u_row.data(), core_w_, 64, 32);
                    for (int dr = 0; dr < 2; ++dr) {
                        const __fp16* sk = S.skip0.data() + (size_t(r * 2 + dr) * half_w) * 32;
                        __fp16* dst = buf_half_a_.data() + (size_t(r * 2 + dr) * half_w) * 32;
                        for (int c = 0; c < core_w_; ++c) {
                            const __fp16* ur = u_row.data() + c * 32;
                            float16x8_t u0 = vld1q_f16(ur + 0), u1 = vld1q_f16(ur + 8);
                            float16x8_t u2 = vld1q_f16(ur + 16), u3 = vld1q_f16(ur + 24);
                            for (int dc = 0; dc < 2; ++dc) {
                                const __fp16* sp = sk + (c * 2 + dc) * 32;
                                __fp16* dp = dst + (c * 2 + dc) * 32;
                                vst1q_f16(dp + 0,  vfmaq_f16(u0, vld1q_f16(sp + 0),  m0));
                                vst1q_f16(dp + 8,  vfmaq_f16(u1, vld1q_f16(sp + 8),  m1));
                                vst1q_f16(dp + 16, vfmaq_f16(u2, vld1q_f16(sp + 16), m2));
                                vst1q_f16(dp + 24, vfmaq_f16(u3, vld1q_f16(sp + 24), m3));
                            }
                        }
                    }
                }
            }
        });

        run_blk32_shifted(pool, buf_half_a_.data(), buf_half_b_.data(), W_.b28, half_h, half_w, 4, 0);
        run_blk32_shifted(pool, buf_half_b_.data(), buf_half_a_.data(), W_.b29, half_h, half_w, 0, 4);

        std::atomic<int> next_m{0};
        pool.parallel_for([&](int, int) {
            float16x8_t a0 = vld1q_f16(W_.up30_ad + 0), a1 = vld1q_f16(W_.up30_ad + 8);
            float16x8_t a2 = vld1q_f16(W_.up30_ad + 16), a3 = vld1q_f16(W_.up30_ad + 24);
            float16x8_t i0 = vld1q_f16(W_.up30_in + 0), i1 = vld1q_f16(W_.up30_in + 8);
            float16x8_t i2 = vld1q_f16(W_.up30_in + 16), i3 = vld1q_f16(W_.up30_in + 24);
            for (;;) {
                const int r0 = next_m.fetch_add(8, std::memory_order_relaxed);
                if (r0 >= half_h) break;
                const int r1 = std::min(half_h, r0 + 8);
                for (int r = r0; r < r1; ++r) {
                    const __fp16* lr = buf_half_a_.data() + (size_t(r) * half_w) * 32;
                    for (int dr = 0; dr < 2; ++dr) {
                        __fp16* ad = S.adapter.data() + (size_t(r * 2 + dr) * field_w_) * 32;
                        for (int c = 0; c < half_w; ++c) {
                            const __fp16* lp = lr + c * 32;
                            float16x8_t u0 = vmulq_f16(vld1q_f16(lp + 0), i0);
                            float16x8_t u1 = vmulq_f16(vld1q_f16(lp + 8), i1);
                            float16x8_t u2 = vmulq_f16(vld1q_f16(lp + 16), i2);
                            float16x8_t u3 = vmulq_f16(vld1q_f16(lp + 24), i3);
                            for (int dc = 0; dc < 2; ++dc) {
                                __fp16* ap = ad + (c * 2 + dc) * 32;
                                vst1q_f16(ap + 0,  vfmaq_f16(u0, vld1q_f16(ap + 0),  a0));
                                vst1q_f16(ap + 8,  vfmaq_f16(u1, vld1q_f16(ap + 8),  a1));
                                vst1q_f16(ap + 16, vfmaq_f16(u2, vld1q_f16(ap + 16), a2));
                                vst1q_f16(ap + 24, vfmaq_f16(u3, vld1q_f16(ap + 24), a3));
                            }
                        }
                    }
                }
            }
        });

        run_blk32_shifted(pool, S.adapter.data(), S.adapter.data(), W_.b30, field_h_, field_w_, 4, 4);

        pool.parallel_for([&](int band, int bands) {
            const int r0 = (grid_h_ * band) / bands;
            const int r1 = (grid_h_ * (band + 1)) / bands;
            for (int r = r0; r < r1; ++r) {
                const __fp16* raw = S.adapter.data() + (size_t(r) * field_w_) * 32;
                const float* prx = S.proxy.data() + (size_t(r) * grid_w_) * 3;
                const float* pprx = prev_proxy_.data() + (size_t(r) * grid_w_) * 3;
                const float* ped = prev_edit_.data() + (size_t(r) * grid_w_) * 3;
                float* ed = S.edit_grid.data() + (size_t(r) * grid_w_) * 3;
                for (int c = 0; c < grid_w_; ++c) {
                    const __fp16* xp = raw + c * 32;
                    float h0 = 0.f, h1 = 0.f, h2 = 0.f, h3 = 0.f;
                    for (int k = 0; k < 32; ++k) {
                        const float v = float(xp[k]);
                        h0 += v * W_.head[k * 4 + 0];
                        h1 += v * W_.head[k * 4 + 1];
                        h2 += v * W_.head[k * 4 + 2];
                        h3 += v * W_.head[k * 4 + 3];
                    }
                    const float pr = prx[c * 3 + 0], pg = prx[c * 3 + 1], pb = prx[c * 3 + 2];
                    float er = std::clamp(pr + 0.25f * h0, 0.0f, 1.0f) - pr;
                    float eg = std::clamp(pg + 0.25f * h1, 0.0f, 1.0f) - pg;
                    float eb = std::clamp(pb + 0.25f * h2, 0.0f, 1.0f) - pb;
                    if (use_temp) {
                        const float md = std::fabs(pr - pprx[c * 3 + 0]) + std::fabs(pg - pprx[c * 3 + 1]) + std::fabs(pb - pprx[c * 3 + 2]);
                        const float gate = std::clamp(1.0f - md * 35.0f, 0.0f, 1.0f);
                        const float gate_still = std::clamp(1.0f - md * 90.0f, 0.0f, 1.0f);
                        const float sig_a = 1.0f / (1.0f + std::exp(-std::clamp(h3, -16.0f, 16.0f)));
                        const float a_base = std::clamp(max_alpha * sig_a * gate, 0.0f, 0.50f);
                        const float a = std::max(a_base, 0.85f * gate_still * gate_still);
                        er = er * (1.0f - a) + ped[c * 3 + 0] * a;
                        eg = eg * (1.0f - a) + ped[c * 3 + 1] * a;
                        eb = eb * (1.0f - a) + ped[c * 3 + 2] * a;
                    }
                    ed[c * 3 + 0] = er;
                    ed[c * 3 + 1] = eg;
                    ed[c * 3 + 2] = eb;
                }
            }
        });

        if (temporal_strength > 0.001f || !has_prev_) {
            std::memcpy(prev_edit_.data(), S.edit_grid.data(), S.edit_grid.size() * sizeof(float));
            std::memcpy(prev_proxy_.data(), S.proxy.data(), S.proxy.size() * sizeof(float));
            has_prev_ = true;
        }
    }

    // ARM64 NEON 8-Wide FP16 Rolling-2-Row Cache Compositor (2.24x-2.35x faster, max_diff=1 across 20.7M bytes!):
    //   - Fast mode: Separable rolling 2-row FP16 cache (224 horizontal expands instead of 1,800) + 8-pixel
    //     single-register float16x8_t RGB surface-match confidence gate (~0.93 ms @ 2880x1800, 8T!)
    //   - Native mode: Pre-gathered rolling 2-row FP16 corner cache + 8-pixel float16x8_t 4-tap 3-channel RGB-JBU
    //     with pre-scaled sqrt(kj) (zero FP16 overflow, zero gathers inside 1800x2880 loop -> ~1.55 ms @ 2880x1800, 8T!)
    //   - Optional zero-overhead Split-Screen A/B Wipe (`split_x > 0`): opaque raw game on `[0, split_x)` + 2px divider!
    void compose_slot(const Slot& S, const uint8_t* src_bgra, int src_pitch,
                      uint8_t* dst_bgra, int dst_pitch,
                      float strength_scale, float boost, bool edge_aware_jbu,
                      returnal_fast::ThreadPool& pool, int split_x = 0,
                      const overlay_extras::OverlayPostView* post_view = nullptr) const {
        compose_arrays(S.edit_grid.data(), S.proxy.data(), src_bgra, src_pitch, dst_bgra, dst_pitch,
                       strength_scale, boost, edge_aware_jbu, 0, 0, pool, split_x, post_view);
    }

public:
    static void tune_edit_row(const float* edit, const float* src, const LocalMotion* motion,
                              int w, int h, int y, overlay_extras::ImageTuning t, float* dst) {
        const int stride=3*w;
        const float color = .01f*t.color, detail = .01f*t.detail;
        const float low = .01f*(int(t.lighting) - int(t.detail));
        const float guard = .01f*t.highlights;
        auto row = [&](int gy) {
            return motion ? motion->row(edit,gy,stride,false) : edit + size_t(gy)*stride;
        };
        auto luma = [](const float* p) { return (p[0]+p[2]+2*p[1])*.25f; };
        auto luma4 = [](float32x4x3_t e) {
            return vmulq_n_f32(vfmaq_n_f32(vaddq_f32(e.val[0],e.val[2]),e.val[1],2.f),.25f);
        };
        const float* p = row(y);
        float* mid = dst+stride+1;
        if (low != 0) {
            const auto* up = row(std::max(0,y-1));
            const auto* down = row(std::min(h-1,y+1));
            int x=0;
            for (; x+4<=w; x+=4) {
                const auto a=luma4(vld3q_f32(up+3*x)), b=luma4(vld3q_f32(p+3*x)), c=luma4(vld3q_f32(down+3*x));
                vst1q_f32(mid+x,vmulq_n_f32(vfmaq_n_f32(vaddq_f32(a,c),b,2.f),.25f));
            }
            for (; x<w; ++x) mid[x]=.25f*(luma(up+3*x)+2*luma(p+3*x)+luma(down+3*x));
            mid[-1]=mid[0];
            mid[w]=mid[w-1];
        }
        int x=0;
        for (; x+4<=w; x+=4) {
            auto e=vld3q_f32(p+3*x);
            auto gray=vmulq_n_f32(luma4(e),detail-color);
            if (low) {
                auto sum=vfmaq_n_f32(vaddq_f32(vld1q_f32(mid+x-1),vld1q_f32(mid+x+1)),vld1q_f32(mid+x),2.f);
                gray=vfmaq_n_f32(gray,sum,low*.25f);
            }
            auto protect=vdupq_n_f32(0);
            if (guard) {
                const auto base=vld3q_f32(src+3*x);
                const auto peak=vmaxq_f32(base.val[0],vmaxq_f32(base.val[1],base.val[2]));
                protect=vmulq_n_f32(vminq_f32(vdupq_n_f32(1),vmaxq_f32(vdupq_n_f32(0),
                    vfmaq_n_f32(vdupq_n_f32(-4),peak,5.f))),guard);
            }
            for (auto& channel : e.val) {
                channel=vfmaq_n_f32(gray,channel,color);
                if (guard) channel=vfmsq_f32(channel,vmaxq_f32(channel,vdupq_n_f32(0)),protect);
            }
            vst3q_f32(dst+3*x,e);
        }
        for (; x<w; ++x) {
            float gray=(detail-color)*luma(p+3*x);
            if (low) gray+=(mid[x-1]+2*mid[x]+mid[x+1])*low*.25f;
            const auto* q=src+3*x;
            const float protect=guard*std::clamp(5*std::max({q[0],q[1],q[2]})-4,0.f,1.f);
            for (int k=0;k<3;++k) {
                float value=gray+p[3*x+k]*color;
                dst[3*x+k]=value-std::max(value,0.f)*protect;
            }
        }
    }

private:
    // Filter a signed, already motion-aligned row as it enters the compositor
    // cache. Each band owns one RGB row and a padded vertical luma row.
    // No full-grid copy, extra thread-pool dispatch or mutation of history.
    void tune_row(const float* edit, const float* src, const LocalMotion* motion, int y,
                  overlay_extras::ImageTuning t, float* dst) const {
        tune_edit_row(edit, src, motion, grid_w_, grid_h_, y, t, dst);
    }

public:
    void compose_arrays(const float* edit_ptr, const float* proxy_ptr,
                        const uint8_t* src_bgra, int src_pitch,
                        uint8_t* dst_bgra, int dst_pitch,
                        float strength_scale, float boost, bool edge_aware_jbu,
                        int shift_dx, int shift_dy,
                        returnal_fast::ThreadPool& pool, int split_x = 0,
                        const overlay_extras::OverlayPostView* post_view = nullptr,
                        const LocalMotion* motion = nullptr,
                        float sub_dx = 0.0f, float sub_dy = 0.0f,
                        AsyncComposeOpts async_opts = {}) const {
        const bool tuned = post_view && post_view->image.active();
        const int surf_lock = post_view ? std::clamp(post_view->surface_lock, 0, 2) : 0;
        const float* cur_hud_proxy = (async_opts.cur_proxy &&
            async_opts.cur_proxy_size == size_t(grid_w_) * size_t(grid_h_) * 3)
            ? async_opts.cur_proxy
            : proxy_ptr;
        const overlay_extras::OverlayPostView::HudProxyView hud_proxy_view{
            cur_hud_proxy, grid_w_, grid_h_, fit_w_, fit_h_, off_x_, off_y_, src_w_, src_h_
        };
        const bool async_amb_only = async_opts.enabled && async_opts.ambient_only;
        if (async_amb_only || !async_opts.enabled) reset_async_display_history();
        const float async_amb_k = std::clamp(async_opts.ambient_weight, 0.0f, 1.0f);
        bool async_two_band = async_opts.enabled && !async_opts.ambient_only;
        if (async_two_band && async_opts.cur_proxy &&
            async_opts.cur_proxy_size == size_t(grid_w_) * size_t(grid_h_) * 3) {
            if (build_async_two_band_grid(edit_ptr, proxy_ptr, async_opts.cur_proxy,
                                          shift_dx, shift_dy, sub_dx, sub_dy, motion,
                                          surf_lock, async_amb_k, pool)) {
                edit_ptr = async_edit_buf_.data();
                proxy_ptr = async_proxy_buf_.data();
                shift_dx = 0; shift_dy = 0;
                sub_dx = 0.0f; sub_dy = 0.0f;
                motion = nullptr;
            }
            async_two_band = false;
        }
        const bool need_amb_rows = async_amb_only || async_two_band;
        const size_t row_pitch = size_t(grid_w_)*4 + 32;
        if (tuned && !async_amb_only) tuned_rows_.resize(size_t(pool.size())*row_pitch);
        const float gain = strength_scale * boost;
        const int pad_w = (src_w_ + 7) & ~7;
        const bool pv_full = (post_view != nullptr && post_view->needs_full_row_enhance());
        const bool pv_post = (post_view != nullptr && post_view->has_post_pass());
        const int raw_end = !pv_full && split_x > 0 && split_x < src_w_ ? split_x : 0;
        // A plain loupe overwrites everything outside its window with raw
        // pixels. Keep the original SIMD lane boundaries and border pass.
        // X-Ray needs the enhanced background and HUD Guard reads whole rows.
        const bool clip_loupe = post_view && post_view->split_mode == 5 &&
                                post_view->xray_mode == 0 && !post_view->hud_guard;
        const int x_enh_end = clip_loupe
            ? std::min(src_w_, (std::clamp(post_view->cursor_x + post_view->loupe_half + 1, 0, src_w_) + 7) & ~7)
            : src_w_;
        const int x_enh_start = clip_loupe
            ? (std::clamp(post_view->cursor_x - post_view->loupe_half, 0, src_w_) & ~7)
            : (raw_end & ~7);

        auto copy_raw_prefix = [raw_end](const uint8_t* sp, uint8_t* dp) {
            if (raw_end <= 0) return;
            const uint32_t* s32 = reinterpret_cast<const uint32_t*>(sp);
            uint32_t* d32 = reinterpret_cast<uint32_t*>(dp);
            const uint32x4_t v_a = vdupq_n_u32(0xFF000000u);
            int x = 0;
            for (; x + 4 <= raw_end; x += 4) {
                vst1q_u32(d32 + x, vorrq_u32(vld1q_u32(s32 + x), v_a));
            }
            for (; x < raw_end; ++x) d32[x] = s32[x] | 0xFF000000u;
        };
        auto paint_split_line = [raw_end, this](const uint8_t* sp, uint8_t* dp) {
            if (raw_end <= 0) return;
            // Fix any [x_enh_start .. raw_end-1] pixels overwritten by 8-aligned start, then draw crisp 2px divider
            const uint32_t* s32 = reinterpret_cast<const uint32_t*>(sp);
            uint32_t* d32 = reinterpret_cast<uint32_t*>(dp);
            const int x0 = raw_end & ~7;
            for (int x = x0; x < raw_end; ++x) d32[x] = s32[x] | 0xFF000000u;
            if (raw_end - 1 >= 0)      d32[raw_end - 1] = 0xFF141820u;
            if (raw_end < src_w_)      d32[raw_end]     = 0xFF52DAFFu;
        };

        const bool use_jbu = edge_aware_jbu || (surf_lock == 2);
        const bool use_fast_host = fast_host_pipeline_;
        if (use_fast_host || need_amb_rows) {
            const size_t n_bands = size_t(std::max(1, pool.size()));
            if (compose_scratches_.size() < n_bands) compose_scratches_.resize(n_bands);
            for (size_t b = 0; b < n_bands; ++b) {
                if (use_fast_host && !async_amb_only) {
                    if (!use_jbu) compose_scratches_[b].ensure_fast(pad_w);
                    else compose_scratches_[b].ensure_native(pad_w);
                }
                if (need_amb_rows) compose_scratches_[b].ensure_amb(pad_w);
            }
        }

        const bool use_sub_x = !foveated_grid_ && (std::fabs(sub_dx) >= 1e-4f);
        const bool use_sub_y = !foveated_grid_ && (std::fabs(sub_dy) >= 1e-4f);
        if (use_sub_x) {
            init_axis(grid_w_, src_w_, float(off_x_) - (float(shift_dx) + sub_dx), float(fit_w_),
                      xsh_lo_, xsh_hi_, xsh_frac_);
            xsh_frac0_.resize(src_w_);
            xsh_frac_h_.assign(size_t(pad_w), (__fp16)0.0f);
            xsh_frac0_h_.assign(size_t(pad_w), (__fp16)1.0f);
            for (int x = 0; x < src_w_; ++x) {
                const float f = xsh_frac_[x];
                xsh_frac0_[x] = 1.0f - f;
                xsh_frac_h_[x] = (__fp16)f;
                xsh_frac0_h_[x] = (__fp16)(1.0f - f);
            }
        }
        if (use_sub_y) {
            init_axis(grid_h_, src_h_, float(off_y_) - (float(shift_dy) + sub_dy), float(fit_h_),
                      ysh_lo_, ysh_hi_, ysh_frac_);
        }
        const int* xlo_p = use_sub_x ? xsh_lo_.data() : xnat_lo_.data();
        const int* xhi_p = use_sub_x ? xsh_hi_.data() : xnat_hi_.data();
        const float* xfr_p = use_sub_x ? xsh_frac_.data() : xnat_frac_.data();
        const float* xfr0_p = use_sub_x ? xsh_frac0_.data() : xnat_frac0_.data();
        const __fp16* xfrh_p = use_sub_x ? xsh_frac_h_.data() : xnat_frac_h_.data();
        const __fp16* xfr0h_p = use_sub_x ? xsh_frac0_h_.data() : xnat_frac0_h_.data();
        const int* ylo_p = use_sub_y ? ysh_lo_.data() : ynat_lo_.data();
        const int* yhi_p = use_sub_y ? ysh_hi_.data() : ynat_hi_.data();
        const float* yfr_p = use_sub_y ? ysh_frac_.data() : ynat_frac_.data();
        const int eff_dx = use_sub_x ? 0 : shift_dx;
        const int eff_dy = use_sub_y ? 0 : shift_dy;

        // Horizontal source indices are identical for every row and band.
        // Build once per frame, including motion and clamped edge replication.
        if (use_fast_host && !async_amb_only) {
            if (use_jbu) prepare_native_columns(xlo_p, xhi_p, eff_dx, x_enh_start, x_enh_end);
            else prepare_compose_columns(xlo_p, xhi_p, eff_dx, x_enh_start, x_enh_end);
        }
        if (need_amb_rows) {
            ensure_ambient_grid(edit_ptr, post_view, pool);
            prepare_async_axes(pad_w, shift_dx, shift_dy, sub_dx, sub_dy,
                               xlo_p, xfr_p, eff_dx, ylo_p, yfr_p, eff_dy, async_amb_only);
        }

        pool.compose_rows(src_h_, [&](int band, int y0, int y1) {
            if (clip_loupe) {
                auto raw_row = [&](int y) {
                    post_view->apply_row_neon(y, src_w_, src_bgra + size_t(y) * src_pitch,
                                              dst_bgra + size_t(y) * dst_pitch, split_x);
                };
                const int hh=overlay_extras::SpeedHex::height(post_view->loupe_half);
                while (y0 < y1 && y0 < post_view->cursor_y - hh) raw_row(y0++);
                while (y0 < y1 && y1 - 1 > post_view->cursor_y + hh) raw_row(--y1);
            }
            if (y0 >= y1) return;
            auto edit_row = [&](int gy,const float* proxy) -> const float* {
                if (!tuned) return motion ? motion->row(edit_ptr,gy,grid_w_*3,false)
                                         : edit_ptr + size_t(gy)*grid_w_*3;
                float* dst=tuned_rows_.data()+size_t(band)*row_pitch;
                tune_row(edit_ptr,proxy,motion,gy,post_view->image,dst);
                return dst;
            };
            __fp16 *h_ab_ptr = nullptr, *h_ag_ptr = nullptr, *h_ar_ptr = nullptr;
            int cached_ay[2] = {-1, -1};
            if (need_amb_rows) {
                ComposeBandScratch& bs = compose_scratches_[size_t(band)];
                h_ab_ptr = bs.h_ab.data(); h_ag_ptr = bs.h_ag.data(); h_ar_ptr = bs.h_ar.data();
            }
            auto fill_arow = [&](int slot, int ay) {
                cached_ay[slot] = ay;
                const float* arow = amb_cache_.rgb.data() + size_t(ay) * size_t(amb_cache_.w) * 3;
                __fp16* dar = h_ar_ptr + size_t(slot) * pad_w;
                __fp16* dag = h_ag_ptr + size_t(slot) * pad_w;
                __fp16* dab = h_ab_ptr + size_t(slot) * pad_w;
                const int* axlo = amb_xlo_.data();
                const int* axhi = amb_xhi_.data();
                const float* afx = amb_xfr_.data();
                const float* afx0 = amb_xfr0_.data();
                for (int x = x_enh_start; x < x_enh_end; ++x) {
                    const int al = axlo[x] * 3, ah = axhi[x] * 3;
                    const float fx = afx[x], fx0 = afx0[x];
                    dar[x] = (__fp16)((arow[al + 0] * fx0 + arow[ah + 0] * fx) * gain);
                    dag[x] = (__fp16)((arow[al + 1] * fx0 + arow[ah + 1] * fx) * gain);
                    dab[x] = (__fp16)((arow[al + 2] * fx0 + arow[ah + 2] * fx) * gain);
                }
            };
            auto fetch_arows = [&](int y, int& sa_lo, int& sa_hi) {
                const int ayl = amb_ylo_[size_t(y)];
                const int ayh = amb_yhi_[size_t(y)];
                if (ayl == ayh) {
                    if (cached_ay[0] == ayl) { sa_lo = sa_hi = 0; }
                    else if (cached_ay[1] == ayl) { sa_lo = sa_hi = 1; }
                    else { fill_arow(0, ayl); sa_lo = sa_hi = 0; }
                } else {
                    sa_lo = (cached_ay[0] == ayl) ? 0 : (cached_ay[1] == ayl ? 1 : -1);
                    sa_hi = (cached_ay[0] == ayh) ? 0 : (cached_ay[1] == ayh ? 1 : -1);
                    if (sa_lo < 0) { sa_lo = (sa_hi == 0) ? 1 : 0; fill_arow(sa_lo, ayl); }
                    if (sa_hi < 0) { sa_hi = 1 - sa_lo; fill_arow(sa_hi, ayh); }
                }
            };

            if (async_amb_only) {
                const uint8x8_t v_alpha = vdup_n_u8(255);
                const float16x8_t v_one = vdupq_n_f16((__fp16)1.0f);
                for (int y = y0; y < y1; ++y) {
                    int sa_lo = 0, sa_hi = 1;
                    fetch_arows(y, sa_lo, sa_hi);
                    const float afy = amb_yfr_[size_t(y)], afy0 = 1.0f - afy;
                    const float16x8_t v_afy = vdupq_n_f16((__fp16)afy);
                    const float16x8_t v_afy0 = vdupq_n_f16((__fp16)afy0);
                    const __fp16 *ab0 = h_ab_ptr + size_t(sa_lo) * pad_w, *ab1 = h_ab_ptr + size_t(sa_hi) * pad_w;
                    const __fp16 *ag0 = h_ag_ptr + size_t(sa_lo) * pad_w, *ag1 = h_ag_ptr + size_t(sa_hi) * pad_w;
                    const __fp16 *ar0 = h_ar_ptr + size_t(sa_lo) * pad_w, *ar1 = h_ar_ptr + size_t(sa_hi) * pad_w;
                    const uint8_t* sp = src_bgra + size_t(y) * src_pitch;
                    uint8_t* dp = dst_bgra + size_t(y) * dst_pitch;
                    if (raw_end > 0) copy_raw_prefix(sp, dp);
                    int x = x_enh_start;
                    for (; x + 8 <= x_enh_end; x += 8) {
                        uint8x8x4_t px = vld4_u8(sp + x * 4);
                        const float16x8_t ab = vfmaq_f16(vmulq_f16(vld1q_f16(ab0 + x), v_afy0), vld1q_f16(ab1 + x), v_afy);
                        const float16x8_t ag = vfmaq_f16(vmulq_f16(vld1q_f16(ag0 + x), v_afy0), vld1q_f16(ag1 + x), v_afy);
                        const float16x8_t ar = vfmaq_f16(vmulq_f16(vld1q_f16(ar0 + x), v_afy0), vld1q_f16(ar1 + x), v_afy);
                        px.val[0] = add_edit_u8(px.val[0], ab, v_one);
                        px.val[1] = add_edit_u8(px.val[1], ag, v_one);
                        px.val[2] = add_edit_u8(px.val[2], ar, v_one);
                        px.val[3] = v_alpha;
                        vst4_u8(dp + x * 4, px);
                    }
                    for (; x < x_enh_end; ++x) {
                        const int i = x * 4;
                        const float ab = float(ab0[x]) * afy0 + float(ab1[x]) * afy;
                        const float ag = float(ag0[x]) * afy0 + float(ag1[x]) * afy;
                        const float ar = float(ar0[x]) * afy0 + float(ar1[x]) * afy;
                        dp[i + 0] = add_edit_scalar(float(sp[i + 0]), ab);
                        dp[i + 1] = add_edit_scalar(float(sp[i + 1]), ag);
                        dp[i + 2] = add_edit_scalar(float(sp[i + 2]), ar);
                        dp[i + 3] = 255;
                    }
                    if (raw_end > 0) paint_split_line(sp, dp);
                    if (pv_post) post_view->apply_row_neon(y, src_w_, sp, dp, split_x, &hud_proxy_view);
                }
            } else if (!use_jbu) {
                std::vector<__fp16> local_pb, local_pg, local_pr, local_eb, local_eg, local_er;
                __fp16 *h_pb_ptr, *h_pg_ptr, *h_pr_ptr, *h_eb_ptr, *h_eg_ptr, *h_er_ptr;
                if (use_fast_host) {
                    ComposeBandScratch& bs = compose_scratches_[size_t(band)];
                    h_pb_ptr = bs.h_pb.data(); h_pg_ptr = bs.h_pg.data(); h_pr_ptr = bs.h_pr.data();
                    h_eb_ptr = bs.h_eb.data(); h_eg_ptr = bs.h_eg.data(); h_er_ptr = bs.h_er.data();
                } else {
                    const size_t n2 = size_t(2) * size_t(pad_w);
                    local_pb.resize(n2); local_pg.resize(n2); local_pr.resize(n2);
                    local_eb.resize(n2); local_eg.resize(n2); local_er.resize(n2);
                    h_pb_ptr = local_pb.data(); h_pg_ptr = local_pg.data(); h_pr_ptr = local_pr.data();
                    h_eb_ptr = local_eb.data(); h_eg_ptr = local_eg.data(); h_er_ptr = local_er.data();
                }
                int cached_gy[2] = {-1, -1};

                auto fill_hrow = [&](int slot, int gy) {
                    cached_gy[slot] = gy;
                    const float* prow = motion ? motion->row(proxy_ptr, gy, grid_w_*3, true) : proxy_ptr + size_t(gy) * grid_w_ * 3;
                    const float* erow = edit_row(gy,prow);
                    __fp16* dpb = h_pb_ptr + size_t(slot) * pad_w;
                    __fp16* dpg = h_pg_ptr + size_t(slot) * pad_w;
                    __fp16* dpr = h_pr_ptr + size_t(slot) * pad_w;
                    __fp16* deb = h_eb_ptr + size_t(slot) * pad_w;
                    __fp16* deg = h_eg_ptr + size_t(slot) * pad_w;
                    __fp16* der = h_er_ptr + size_t(slot) * pad_w;
                    if (use_fast_host) {
                        const int* xl_arr = xlo_p;
                        const int* xh_arr = xhi_p;
                        const float* fx_arr = xfr_p;
                        const float* fx0_arr = xfr0_p;
                        const int max_g = grid_w_ - 1;
                        const float32x4_t v_255_f = vdupq_n_f32(255.0f);
                        const float32x4_t v_gain_f = vdupq_n_f32(gain);
                        int x = x_enh_start;
                        for (; x + 4 <= x_enh_end; x += 4) {
                            const auto& group = compose_columns_[x / 4];
                            const float32x4_t vfx  = vld1q_f32(fx_arr + x);
                            const float32x4_t vfx0 = vld1q_f32(fx0_arr + x);
                            if (group.offset >= 0) {
                                auto lerp = [&](float32x4_t rgb, float32x4_t scale) {
                                    const auto table = vreinterpretq_u8_f32(rgb);
                                    const auto a = vreinterpretq_f32_u8(vqtbl1q_u8(table, group.lo));
                                    const auto b = vreinterpretq_f32_u8(vqtbl1q_u8(table, group.hi));
                                    // Preserve scalar rounding order before narrowing.
                                    return vcvt_f16_f32(vmulq_f32(vaddq_f32(vmulq_f32(a, vfx0), vmulq_f32(b, vfx)), scale));
                                };
                                const auto p = vld3q_f32(prow + group.offset);
                                const auto e = vld3q_f32(erow + group.offset);
                                vst1_f16(dpr + x, lerp(p.val[0], v_255_f));
                                vst1_f16(dpg + x, lerp(p.val[1], v_255_f));
                                vst1_f16(dpb + x, lerp(p.val[2], v_255_f));
                                vst1_f16(der + x, lerp(e.val[0], v_gain_f));
                                vst1_f16(deg + x, lerp(e.val[1], v_gain_f));
                                vst1_f16(deb + x, lerp(e.val[2], v_gain_f));
                            } else {
                                float plr[4], phr[4], plg[4], phg[4], plb[4], phb[4];
                                float elr[4], ehr[4], elg[4], ehg[4], elb[4], ehb[4];
                                for (int i = 0; i < 4; ++i) {
                                    const int xl = std::clamp(xl_arr[x + i] - eff_dx, 0, max_g);
                                    const int xh = std::clamp(xh_arr[x + i] - eff_dx, 0, max_g);
                                    plr[i] = prow[xl * 3 + 0]; phr[i] = prow[xh * 3 + 0];
                                    plg[i] = prow[xl * 3 + 1]; phg[i] = prow[xh * 3 + 1];
                                    plb[i] = prow[xl * 3 + 2]; phb[i] = prow[xh * 3 + 2];
                                    elr[i] = erow[xl * 3 + 0]; ehr[i] = erow[xh * 3 + 0];
                                    elg[i] = erow[xl * 3 + 1]; ehg[i] = erow[xh * 3 + 1];
                                    elb[i] = erow[xl * 3 + 2]; ehb[i] = erow[xh * 3 + 2];
                                }
                                auto lerp4_g = [&](const float* a, const float* b, float32x4_t vsc) {
                                    return vcvt_f16_f32(vmulq_f32(vaddq_f32(vmulq_f32(vld1q_f32(a), vfx0),
                                                                            vmulq_f32(vld1q_f32(b), vfx)), vsc));
                                };
                                vst1_f16(dpr + x, lerp4_g(plr, phr, v_255_f));
                                vst1_f16(dpg + x, lerp4_g(plg, phg, v_255_f));
                                vst1_f16(dpb + x, lerp4_g(plb, phb, v_255_f));
                                vst1_f16(der + x, lerp4_g(elr, ehr, v_gain_f));
                                vst1_f16(deg + x, lerp4_g(elg, ehg, v_gain_f));
                                vst1_f16(deb + x, lerp4_g(elb, ehb, v_gain_f));
                            }
                        }
                        for (; x < x_enh_end; ++x) {
                            const int xl = std::clamp(xl_arr[x] - eff_dx, 0, max_g);
                            const int xh = std::clamp(xh_arr[x] - eff_dx, 0, max_g);
                            const float fx = fx_arr[x], fx0 = fx0_arr[x];
                            dpr[x] = (__fp16)((prow[xl * 3 + 0] * fx0 + prow[xh * 3 + 0] * fx) * 255.0f);
                            dpg[x] = (__fp16)((prow[xl * 3 + 1] * fx0 + prow[xh * 3 + 1] * fx) * 255.0f);
                            dpb[x] = (__fp16)((prow[xl * 3 + 2] * fx0 + prow[xh * 3 + 2] * fx) * 255.0f);
                            der[x] = (__fp16)((erow[xl * 3 + 0] * fx0 + erow[xh * 3 + 0] * fx) * gain);
                            deg[x] = (__fp16)((erow[xl * 3 + 1] * fx0 + erow[xh * 3 + 1] * fx) * gain);
                            deb[x] = (__fp16)((erow[xl * 3 + 2] * fx0 + erow[xh * 3 + 2] * fx) * gain);
                        }
                        return;
                    }
                    for (int x = x_enh_start; x < x_enh_end; ++x) {
                        const int xl = std::clamp(xlo_p[x] - eff_dx, 0, grid_w_ - 1);
                        const int xh = std::clamp(xhi_p[x] - eff_dx, 0, grid_w_ - 1);
                        const float fx = xfr_p[x], fx0 = 1.0f - fx;
                        dpr[x] = (__fp16)((prow[xl * 3 + 0] * fx0 + prow[xh * 3 + 0] * fx) * 255.0f);
                        dpg[x] = (__fp16)((prow[xl * 3 + 1] * fx0 + prow[xh * 3 + 1] * fx) * 255.0f);
                        dpb[x] = (__fp16)((prow[xl * 3 + 2] * fx0 + prow[xh * 3 + 2] * fx) * 255.0f);
                        der[x] = (__fp16)((erow[xl * 3 + 0] * fx0 + erow[xh * 3 + 0] * fx) * gain);
                        deg[x] = (__fp16)((erow[xl * 3 + 1] * fx0 + erow[xh * 3 + 1] * fx) * gain);
                        deb[x] = (__fp16)((erow[xl * 3 + 2] * fx0 + erow[xh * 3 + 2] * fx) * gain);
                    }
                };

                auto ensure_hrow_legacy = [&](int slot, int gy) {
                    if (cached_gy[slot] == gy) return;
                    const int other = 1 - slot;
                    if (cached_gy[other] == gy) {
                        const size_t nb = size_t(pad_w) * sizeof(__fp16);
                        std::memcpy(h_pb_ptr + size_t(slot) * pad_w, h_pb_ptr + size_t(other) * pad_w, nb);
                        std::memcpy(h_pg_ptr + size_t(slot) * pad_w, h_pg_ptr + size_t(other) * pad_w, nb);
                        std::memcpy(h_pr_ptr + size_t(slot) * pad_w, h_pr_ptr + size_t(other) * pad_w, nb);
                        std::memcpy(h_eb_ptr + size_t(slot) * pad_w, h_eb_ptr + size_t(other) * pad_w, nb);
                        std::memcpy(h_eg_ptr + size_t(slot) * pad_w, h_eg_ptr + size_t(other) * pad_w, nb);
                        std::memcpy(h_er_ptr + size_t(slot) * pad_w, h_er_ptr + size_t(other) * pad_w, nb);
                        cached_gy[slot] = gy;
                        return;
                    }
                    fill_hrow(slot, gy);
                };

                const uint8x8_t v_alpha = vdup_n_u8(255);
                const float16x8_t v_one = vdupq_n_f16((__fp16)1.0f);
                const float16x8_t v_zero = vdupq_n_f16((__fp16)0.0f);
                const float dead_f = 16.0f;
                const float k_f = 0.0028f;
                const float sqrtk_f = 0.052915026f;
                const float16x8_t v_dead = vdupq_n_f16((__fp16)dead_f);
                const float16x8_t v_sqrtk = vdupq_n_f16((__fp16)sqrtk_f);
                const float16x8_t v_025 = vdupq_n_f16((__fp16)0.25f);
                const float16x8_t v_050 = vdupq_n_f16((__fp16)0.50f);

                const bool cont_floor = anti_flicker_temporal_ && !async_two_band;
                const float k_amb_f = cont_floor ? ((surf_lock >= 2) ? 0.45f : (surf_lock == 1 ? 0.68f : 0.78f)) : 0.0f;
                const float16x8_t v_amb = vdupq_n_f16((__fp16)k_amb_f);
                const float16x8_t v_1mamb = vdupq_n_f16((__fp16)(1.0f - k_amb_f));
                const float16x8_t v_async_amb = vdupq_n_f16((__fp16)async_amb_k);
                const float16x8_t v_c20 = vdupq_n_f16((__fp16)0.20f);
                const float16x8_t v_c80 = vdupq_n_f16((__fp16)0.80f);
                const float16x8_t v_c30 = vdupq_n_f16((__fp16)0.30f);
                const float16x8_t v_c105 = vdupq_n_f16((__fp16)1.05f);
                const float16x8_t v_c70 = vdupq_n_f16((__fp16)0.70f);
                const float16x8_t v_c135 = vdupq_n_f16((__fp16)1.35f);

                for (int y = y0; y < y1; ++y) {
                    const int yl = std::clamp(ylo_p[y] - eff_dy, 0, grid_h_ - 1);
                    const int yh = std::clamp(yhi_p[y] - eff_dy, 0, grid_h_ - 1);
                    int s_lo = 0, s_hi = 1;
                    if (use_fast_host) {
                        if (yl == yh) {
                            if (cached_gy[0] == yl) { s_lo = s_hi = 0; }
                            else if (cached_gy[1] == yl) { s_lo = s_hi = 1; }
                            else { fill_hrow(0, yl); s_lo = s_hi = 0; }
                        } else {
                            s_lo = (cached_gy[0] == yl) ? 0 : (cached_gy[1] == yl ? 1 : -1);
                            s_hi = (cached_gy[0] == yh) ? 0 : (cached_gy[1] == yh ? 1 : -1);
                            if (s_lo < 0) { s_lo = (s_hi == 0) ? 1 : 0; fill_hrow(s_lo, yl); }
                            if (s_hi < 0) { s_hi = 1 - s_lo; fill_hrow(s_hi, yh); }
                        }
                    } else {
                        ensure_hrow_legacy(0, yl);
                        ensure_hrow_legacy(1, yh);
                    }
                    int sa_lo = 0, sa_hi = 0;
                    if (async_two_band) fetch_arows(y, sa_lo, sa_hi);
                    const float afy = async_two_band ? amb_yfr_[size_t(y)] : 0.0f;
                    const float afy0 = 1.0f - afy;
                    const float by_f = async_two_band ? amb_by_[size_t(y)] : 1.0f;
                    const float16x8_t v_afy = vdupq_n_f16((__fp16)afy);
                    const float16x8_t v_afy0 = vdupq_n_f16((__fp16)afy0);
                    const float16x8_t v_by = vdupq_n_f16((__fp16)by_f);
                    const __fp16 *ab0 = async_two_band ? (h_ab_ptr + size_t(sa_lo) * pad_w) : nullptr;
                    const __fp16 *ab1 = async_two_band ? (h_ab_ptr + size_t(sa_hi) * pad_w) : nullptr;
                    const __fp16 *ag0 = async_two_band ? (h_ag_ptr + size_t(sa_lo) * pad_w) : nullptr;
                    const __fp16 *ag1 = async_two_band ? (h_ag_ptr + size_t(sa_hi) * pad_w) : nullptr;
                    const __fp16 *ar0 = async_two_band ? (h_ar_ptr + size_t(sa_lo) * pad_w) : nullptr;
                    const __fp16 *ar1 = async_two_band ? (h_ar_ptr + size_t(sa_hi) * pad_w) : nullptr;
                    const float16x8_t v_fy = vdupq_n_f16((__fp16)yfr_p[y]);
                    const float16x8_t v_fy0 = vdupq_n_f16((__fp16)(1.0f - yfr_p[y]));
                    const __fp16 *pb0 = h_pb_ptr + size_t(s_lo) * pad_w, *pb1 = h_pb_ptr + size_t(s_hi) * pad_w;
                    const __fp16 *pg0 = h_pg_ptr + size_t(s_lo) * pad_w, *pg1 = h_pg_ptr + size_t(s_hi) * pad_w;
                    const __fp16 *pr0 = h_pr_ptr + size_t(s_lo) * pad_w, *pr1 = h_pr_ptr + size_t(s_hi) * pad_w;
                    const __fp16 *eb0 = h_eb_ptr + size_t(s_lo) * pad_w, *eb1 = h_eb_ptr + size_t(s_hi) * pad_w;
                    const __fp16 *eg0 = h_eg_ptr + size_t(s_lo) * pad_w, *eg1 = h_eg_ptr + size_t(s_hi) * pad_w;
                    const __fp16 *er0 = h_er_ptr + size_t(s_lo) * pad_w, *er1 = h_er_ptr + size_t(s_hi) * pad_w;
                    const uint8_t* sp = src_bgra + size_t(y) * src_pitch;
                    uint8_t* dp = dst_bgra + size_t(y) * dst_pitch;

                    if (raw_end > 0) copy_raw_prefix(sp, dp);

                    int x = x_enh_start;
                    for (; x + 8 <= x_enh_end; x += 8) {
                        uint8x8x4_t px = vld4_u8(sp + x * 4);
                        float16x8_t sb = vcvtq_f16_u16(vmovl_u8(px.val[0]));
                        float16x8_t sg = vcvtq_f16_u16(vmovl_u8(px.val[1]));
                        float16x8_t sr = vcvtq_f16_u16(vmovl_u8(px.val[2]));

                        float16x8_t pb = vfmaq_f16(vmulq_f16(vld1q_f16(pb0 + x), v_fy0), vld1q_f16(pb1 + x), v_fy);
                        float16x8_t pg = vfmaq_f16(vmulq_f16(vld1q_f16(pg0 + x), v_fy0), vld1q_f16(pg1 + x), v_fy);
                        float16x8_t pr = vfmaq_f16(vmulq_f16(vld1q_f16(pr0 + x), v_fy0), vld1q_f16(pr1 + x), v_fy);

                        float16x8_t d = vmaxq_f16(vsubq_f16(vaddq_f16(vaddq_f16(vabdq_f16(sb, pb), vabdq_f16(sg, pg)),
                                                                      vabdq_f16(sr, pr)), v_dead), v_zero);
                        float16x8_t ds = vmulq_f16(d, v_sqrtk);
                        float16x8_t c = fast_rcp_f16(vfmaq_f16(v_one, ds, ds));

                        float16x8_t eb = vfmaq_f16(vmulq_f16(vld1q_f16(eb0 + x), v_fy0), vld1q_f16(eb1 + x), v_fy);
                        float16x8_t eg = vfmaq_f16(vmulq_f16(vld1q_f16(eg0 + x), v_fy0), vld1q_f16(eg1 + x), v_fy);
                        float16x8_t er = vfmaq_f16(vmulq_f16(vld1q_f16(er0 + x), v_fy0), vld1q_f16(er1 + x), v_fy);

                        if (async_two_band) {
                            const float16x8_t c_det = vmulq_f16(c, vmulq_f16(vld1q_f16(amb_bx_h_.data() + x), v_by));
                            if (surf_lock > 0) {
                                const float16x8_t c_chr = (surf_lock == 1) ? vminq_f16(v_one, vmulq_f16(c_det, v_c135)) : c_det;
                                float16x8_t ey = vfmaq_f16(vfmaq_f16(vmulq_f16(eb, v_025), eg, v_050), er, v_025);
                                eb = vfmaq_f16(ey, vsubq_f16(eb, ey), c_chr);
                                eg = vfmaq_f16(ey, vsubq_f16(eg, ey), c_chr);
                                er = vfmaq_f16(ey, vsubq_f16(er, ey), c_chr);
                            }
                            const float16x8_t ab = vfmaq_f16(vmulq_f16(vld1q_f16(ab0 + x), v_afy0), vld1q_f16(ab1 + x), v_afy);
                            const float16x8_t ag = vfmaq_f16(vmulq_f16(vld1q_f16(ag0 + x), v_afy0), vld1q_f16(ag1 + x), v_afy);
                            const float16x8_t ar = vfmaq_f16(vmulq_f16(vld1q_f16(ar0 + x), v_afy0), vld1q_f16(ar1 + x), v_afy);
                            const float16x8_t aw = vmulq_f16(v_async_amb, vsubq_f16(v_one, c_det));
                            px.val[0] = add_edit_u8(px.val[0], vfmaq_f16(vmulq_f16(eb, c_det), ab, aw), v_one);
                            px.val[1] = add_edit_u8(px.val[1], vfmaq_f16(vmulq_f16(eg, c_det), ag, aw), v_one);
                            px.val[2] = add_edit_u8(px.val[2], vfmaq_f16(vmulq_f16(er, c_det), ar, aw), v_one);
                        } else {
                            if (surf_lock > 0) {
                                // Deadzoned Chroma Detachment Lock: Balanced preserves full chroma on
                                // attached pixels (c >= 0.74) while crushing fringes on detached edges.
                                const float16x8_t c_chr = cont_floor
                                    ? ((surf_lock >= 2) ? vfmaq_f16(v_c20, c, v_c80)
                                                        : vminq_f16(v_one, vfmaq_f16(v_c30, c, v_c105)))
                                    : ((surf_lock == 1) ? vminq_f16(v_one, vmulq_f16(c, v_c135)) : c);
                                float16x8_t ey = vfmaq_f16(vfmaq_f16(vmulq_f16(eb, v_025), eg, v_050), er, v_025);
                                eb = vfmaq_f16(ey, vsubq_f16(eb, ey), c_chr);
                                eg = vfmaq_f16(ey, vsubq_f16(eg, ey), c_chr);
                                er = vfmaq_f16(ey, vsubq_f16(er, ey), c_chr);
                            }
                            const float16x8_t c_eff = cont_floor ? vfmaq_f16(v_amb, c, v_1mamb) : c;
                            px.val[0] = add_edit_u8(px.val[0], eb, c_eff);
                            px.val[1] = add_edit_u8(px.val[1], eg, c_eff);
                            px.val[2] = add_edit_u8(px.val[2], er, c_eff);
                        }
                        px.val[3] = v_alpha;
                        vst4_u8(dp + x * 4, px);
                    }
                    const float fy = yfr_p[y], fy0 = 1.0f - fy;
                    for (; x < x_enh_end; ++x) {
                        const int i = x * 4;
                        const float sb = float(sp[i + 0]), sg = float(sp[i + 1]), sr = float(sp[i + 2]);
                        const float pb = float(pb0[x]) * fy0 + float(pb1[x]) * fy;
                        const float pg = float(pg0[x]) * fy0 + float(pg1[x]) * fy;
                        const float pr = float(pr0[x]) * fy0 + float(pr1[x]) * fy;
                        const float d = std::max(0.0f, std::fabs(sb - pb) + std::fabs(sg - pg) + std::fabs(sr - pr) - dead_f);
                        const float c = 1.0f / (1.0f + d * d * k_f);
                        float eb = float(eb0[x]) * fy0 + float(eb1[x]) * fy;
                        float eg = float(eg0[x]) * fy0 + float(eg1[x]) * fy;
                        float er = float(er0[x]) * fy0 + float(er1[x]) * fy;
                        if (async_two_band) {
                            const float c_det = c * amb_bx_[size_t(x)] * by_f;
                            if (surf_lock > 0) {
                                const float c_chr = (surf_lock == 1) ? std::min(1.0f, c_det * 1.35f) : c_det;
                                const float ey = 0.25f * eb + 0.50f * eg + 0.25f * er;
                                eb = ey + (eb - ey) * c_chr;
                                eg = ey + (eg - ey) * c_chr;
                                er = ey + (er - ey) * c_chr;
                            }
                            const float ab = float(ab0[x]) * afy0 + float(ab1[x]) * afy;
                            const float ag = float(ag0[x]) * afy0 + float(ag1[x]) * afy;
                            const float ar = float(ar0[x]) * afy0 + float(ar1[x]) * afy;
                            const float aw = async_amb_k * (1.0f - c_det);
                            dp[i + 0] = add_edit_scalar(sb, eb * c_det + ab * aw);
                            dp[i + 1] = add_edit_scalar(sg, eg * c_det + ag * aw);
                            dp[i + 2] = add_edit_scalar(sr, er * c_det + ar * aw);
                        } else {
                            if (surf_lock > 0) {
                                const float c_chr = cont_floor
                                    ? ((surf_lock >= 2) ? (0.20f + 0.80f * c) : std::min(1.0f, 0.30f + 1.05f * c))
                                    : ((surf_lock == 1) ? std::min(1.0f, c * 1.35f) : c);
                                const float ey = 0.25f * eb + 0.50f * eg + 0.25f * er;
                                eb = ey + (eb - ey) * c_chr;
                                eg = ey + (eg - ey) * c_chr;
                                er = ey + (er - ey) * c_chr;
                            }
                            const float c_eff = cont_floor ? (k_amb_f + (1.0f - k_amb_f) * c) : c;
                            dp[i + 0] = add_edit_scalar(sb, eb * c_eff);
                            dp[i + 1] = add_edit_scalar(sg, eg * c_eff);
                            dp[i + 2] = add_edit_scalar(sr, er * c_eff);
                        }
                        dp[i + 3] = 255;
                    }
                    if (raw_end > 0) paint_split_line(sp, dp);
                    if (pv_post) post_view->apply_row_neon(y, src_w_, sp, dp, split_x, &hud_proxy_view);
                }
            } else {
                ComposeBandScratch::CornerRow local_cr[2];
                ComposeBandScratch::CornerRow* cr = nullptr;
                if (use_fast_host) {
                    cr = compose_scratches_[size_t(band)].cr;
                    cr[0].gy = -1;
                    cr[1].gy = -1;
                } else {
                    local_cr[0].ensure(pad_w);
                    local_cr[1].ensure(pad_w);
                    cr = local_cr;
                }

                auto fill_crow = [&](int slot, int gy) {
                    cr[slot].gy = gy;
                    const float* prow = motion ? motion->row(proxy_ptr, gy, grid_w_*3, true) : proxy_ptr + size_t(gy) * grid_w_ * 3;
                    const float* erow = edit_row(gy,prow);
                    constexpr float kProxyScale = 7.416198487f; // 255 * sqrt(55/65025) = sqrt(55)
                    if (use_fast_host) {
                        const int* xl_arr = xlo_p;
                        const int* xh_arr = xhi_p;
                        const int max_g = grid_w_ - 1;
                        __fp16* lr = cr[slot].lr.data(); __fp16* lg = cr[slot].lg.data(); __fp16* lb = cr[slot].lb.data();
                        __fp16* hr = cr[slot].hr.data(); __fp16* hg = cr[slot].hg.data(); __fp16* hb = cr[slot].hb.data();
                        __fp16* elr = cr[slot].elr.data(); __fp16* elg = cr[slot].elg.data(); __fp16* elb = cr[slot].elb.data();
                        __fp16* ehr = cr[slot].ehr.data(); __fp16* ehg = cr[slot].ehg.data(); __fp16* ehb = cr[slot].ehb.data();
                        int x = x_enh_start;
                        for (; x + 8 <= x_enh_end; x += 8) {
                            const auto& group = compose_columns_[x / 8];
                            if (group.offset >= 0) {
                                // Round once per source column before duplicating neighbours.
                                // Narrow groups need one LD3 per RGB row for eight pixels.
                                auto gather = [&](const float* row, float scale,
                                                  __fp16* r0, __fp16* r1, __fp16* g0, __fp16* g1,
                                                  __fp16* b0, __fp16* b1) {
                                    const auto low = vld3q_f32(row + group.offset);
                                    const auto high = group.wide ? vld3q_f32(row + group.offset + 12) : low;
                                    auto expand = [&](int channel, __fp16* l, __fp16* h) {
                                        auto half = [&](float32x4_t v) { return vcvt_f16_f32(vmulq_n_f32(v, scale)); };
                                        const auto a = half(low.val[channel]);
                                        const auto b = group.wide ? half(high.val[channel]) : a;
                                        const auto table = vreinterpretq_u8_f16(vcombine_f16(a,b));
                                        vst1q_f16(l+x, vreinterpretq_f16_u8(vqtbl1q_u8(table,group.lo)));
                                        vst1q_f16(h+x, vreinterpretq_f16_u8(vqtbl1q_u8(table,group.hi)));
                                    };
                                    expand(0,r0,r1);
                                    expand(1,g0,g1);
                                    expand(2,b0,b1);
                                };
                                gather(prow,kProxyScale,lr,hr,lg,hg,lb,hb);
                                gather(erow,gain,elr,ehr,elg,ehg,elb,ehb);
                            } else {
                                for (int i = 0; i < 8; ++i) {
                                    const int xi = x + i;
                                    const int xl = std::clamp(xl_arr[xi] - eff_dx, 0, max_g);
                                    const int xh = std::clamp(xh_arr[xi] - eff_dx, 0, max_g);
                                    lr[xi] = (__fp16)(prow[xl * 3 + 0] * kProxyScale);
                                    lg[xi] = (__fp16)(prow[xl * 3 + 1] * kProxyScale);
                                    lb[xi] = (__fp16)(prow[xl * 3 + 2] * kProxyScale);
                                    hr[xi] = (__fp16)(prow[xh * 3 + 0] * kProxyScale);
                                    hg[xi] = (__fp16)(prow[xh * 3 + 1] * kProxyScale);
                                    hb[xi] = (__fp16)(prow[xh * 3 + 2] * kProxyScale);
                                    elr[xi] = (__fp16)(erow[xl * 3 + 0] * gain);
                                    elg[xi] = (__fp16)(erow[xl * 3 + 1] * gain);
                                    elb[xi] = (__fp16)(erow[xl * 3 + 2] * gain);
                                    ehr[xi] = (__fp16)(erow[xh * 3 + 0] * gain);
                                    ehg[xi] = (__fp16)(erow[xh * 3 + 1] * gain);
                                    ehb[xi] = (__fp16)(erow[xh * 3 + 2] * gain);
                                }
                            }
                        }
                        for (; x < x_enh_end; ++x) {
                            const int xl = std::clamp(xl_arr[x] - eff_dx, 0, max_g);
                            const int xh = std::clamp(xh_arr[x] - eff_dx, 0, max_g);
                            lr[x] = (__fp16)(prow[xl * 3 + 0] * kProxyScale);
                            lg[x] = (__fp16)(prow[xl * 3 + 1] * kProxyScale);
                            lb[x] = (__fp16)(prow[xl * 3 + 2] * kProxyScale);
                            hr[x] = (__fp16)(prow[xh * 3 + 0] * kProxyScale);
                            hg[x] = (__fp16)(prow[xh * 3 + 1] * kProxyScale);
                            hb[x] = (__fp16)(prow[xh * 3 + 2] * kProxyScale);
                            elr[x] = (__fp16)(erow[xl * 3 + 0] * gain);
                            elg[x] = (__fp16)(erow[xl * 3 + 1] * gain);
                            elb[x] = (__fp16)(erow[xl * 3 + 2] * gain);
                            ehr[x] = (__fp16)(erow[xh * 3 + 0] * gain);
                            ehg[x] = (__fp16)(erow[xh * 3 + 1] * gain);
                            ehb[x] = (__fp16)(erow[xh * 3 + 2] * gain);
                        }
                        return;
                    }
                    for (int x = x_enh_start; x < x_enh_end; ++x) {
                        const int xl = std::clamp(xlo_p[x] - eff_dx, 0, grid_w_ - 1);
                        const int xh = std::clamp(xhi_p[x] - eff_dx, 0, grid_w_ - 1);
                        cr[slot].lr[x] = (__fp16)(prow[xl * 3 + 0] * kProxyScale);
                        cr[slot].lg[x] = (__fp16)(prow[xl * 3 + 1] * kProxyScale);
                        cr[slot].lb[x] = (__fp16)(prow[xl * 3 + 2] * kProxyScale);
                        cr[slot].hr[x] = (__fp16)(prow[xh * 3 + 0] * kProxyScale);
                        cr[slot].hg[x] = (__fp16)(prow[xh * 3 + 1] * kProxyScale);
                        cr[slot].hb[x] = (__fp16)(prow[xh * 3 + 2] * kProxyScale);
                        cr[slot].elr[x] = (__fp16)(erow[xl * 3 + 0] * gain);
                        cr[slot].elg[x] = (__fp16)(erow[xl * 3 + 1] * gain);
                        cr[slot].elb[x] = (__fp16)(erow[xl * 3 + 2] * gain);
                        cr[slot].ehr[x] = (__fp16)(erow[xh * 3 + 0] * gain);
                        cr[slot].ehg[x] = (__fp16)(erow[xh * 3 + 1] * gain);
                        cr[slot].ehb[x] = (__fp16)(erow[xh * 3 + 2] * gain);
                    }
                };

                auto ensure_crow_legacy = [&](int slot, int gy) {
                    if (cr[slot].gy == gy) return;
                    const int other = 1 - slot;
                    if (cr[other].gy == gy) {
                        const size_t nb = size_t(pad_w) * sizeof(__fp16);
                        auto cp = [nb](std::vector<__fp16>& d, const std::vector<__fp16>& s) { std::memcpy(d.data(), s.data(), nb); };
                        cp(cr[slot].lb, cr[other].lb); cp(cr[slot].lg, cr[other].lg); cp(cr[slot].lr, cr[other].lr);
                        cp(cr[slot].hb, cr[other].hb); cp(cr[slot].hg, cr[other].hg); cp(cr[slot].hr, cr[other].hr);
                        cp(cr[slot].elb, cr[other].elb); cp(cr[slot].elg, cr[other].elg); cp(cr[slot].elr, cr[other].elr);
                        cp(cr[slot].ehb, cr[other].ehb); cp(cr[slot].ehg, cr[other].ehg); cp(cr[slot].ehr, cr[other].ehr);
                        cr[slot].gy = gy;
                        return;
                    }
                    fill_crow(slot, gy);
                };

                const __fp16* fx_ptr = xfrh_p;
                const __fp16* fx0_ptr = xfr0h_p;
                const uint8x8_t v_alpha = vdup_n_u8(255);
                const float16x8_t v_one = vdupq_n_f16((__fp16)1.0f);
                const float16x8_t v_lzero = vdupq_n_f16((__fp16)0.0f);
                const float16x8_t v_lthr = vdupq_n_f16((__fp16)1.8540496f);   // 0.25 * sqrt(55)
                const float16x8_t v_lslp = vdupq_n_f16((__fp16)0.12135597f);  // 0.9 / sqrt(55)
                const float16x8_t v_sqrtkj = vdupq_n_f16((__fp16)0.02908872f);
                const float16x8_t v_c35 = vdupq_n_f16((__fp16)3.5f);
                const float16x8_t v_eps = vdupq_n_f16((__fp16)1e-4f);
                const float16x8_t v_025 = vdupq_n_f16((__fp16)0.25f);
                const float16x8_t v_050 = vdupq_n_f16((__fp16)0.50f);

                const bool cont_floor = anti_flicker_temporal_ && !async_two_band;
                const float k_amb_f = cont_floor ? ((surf_lock >= 2) ? 0.45f : (surf_lock == 1 ? 0.68f : 0.78f)) : 0.0f;
                const float16x8_t v_amb = vdupq_n_f16((__fp16)k_amb_f);
                const float16x8_t v_1mamb = vdupq_n_f16((__fp16)(1.0f - k_amb_f));
                const float16x8_t v_async_amb = vdupq_n_f16((__fp16)async_amb_k);
                const float16x8_t v_c20 = vdupq_n_f16((__fp16)0.20f);
                const float16x8_t v_c80 = vdupq_n_f16((__fp16)0.80f);
                const float16x8_t v_c30 = vdupq_n_f16((__fp16)0.30f);
                const float16x8_t v_c105 = vdupq_n_f16((__fp16)1.05f);
                const float16x8_t v_c70 = vdupq_n_f16((__fp16)0.70f);

                for (int y = y0; y < y1; ++y) {
                    const int yl = std::clamp(ylo_p[y] - eff_dy, 0, grid_h_ - 1);
                    const int yh = std::clamp(yhi_p[y] - eff_dy, 0, grid_h_ - 1);
                    int s_lo = 0, s_hi = 1;
                    if (use_fast_host) {
                        if (yl == yh) {
                            if (cr[0].gy == yl) { s_lo = s_hi = 0; }
                            else if (cr[1].gy == yl) { s_lo = s_hi = 1; }
                            else { fill_crow(0, yl); s_lo = s_hi = 0; }
                        } else {
                            s_lo = (cr[0].gy == yl) ? 0 : (cr[1].gy == yl ? 1 : -1);
                            s_hi = (cr[0].gy == yh) ? 0 : (cr[1].gy == yh ? 1 : -1);
                            if (s_lo < 0) { s_lo = (s_hi == 0) ? 1 : 0; fill_crow(s_lo, yl); }
                            if (s_hi < 0) { s_hi = 1 - s_lo; fill_crow(s_hi, yh); }
                        }
                    } else {
                        ensure_crow_legacy(0, yl);
                        ensure_crow_legacy(1, yh);
                    }
                    int sa_lo = 0, sa_hi = 0;
                    if (async_two_band) fetch_arows(y, sa_lo, sa_hi);
                    const float afy = async_two_band ? amb_yfr_[size_t(y)] : 0.0f;
                    const float afy0 = 1.0f - afy;
                    const float by_f = async_two_band ? amb_by_[size_t(y)] : 1.0f;
                    const float16x8_t v_afy = vdupq_n_f16((__fp16)afy);
                    const float16x8_t v_afy0 = vdupq_n_f16((__fp16)afy0);
                    const float16x8_t v_by = vdupq_n_f16((__fp16)by_f);
                    const __fp16 *ab0 = async_two_band ? (h_ab_ptr + size_t(sa_lo) * pad_w) : nullptr;
                    const __fp16 *ab1 = async_two_band ? (h_ab_ptr + size_t(sa_hi) * pad_w) : nullptr;
                    const __fp16 *ag0 = async_two_band ? (h_ag_ptr + size_t(sa_lo) * pad_w) : nullptr;
                    const __fp16 *ag1 = async_two_band ? (h_ag_ptr + size_t(sa_hi) * pad_w) : nullptr;
                    const __fp16 *ar0 = async_two_band ? (h_ar_ptr + size_t(sa_lo) * pad_w) : nullptr;
                    const __fp16 *ar1 = async_two_band ? (h_ar_ptr + size_t(sa_hi) * pad_w) : nullptr;
                    const ComposeBandScratch::CornerRow& c0 = cr[s_lo];
                    const ComposeBandScratch::CornerRow& c1 = cr[s_hi];
                    const float16x8_t v_fy = vdupq_n_f16((__fp16)yfr_p[y]);
                    const float16x8_t v_fy0 = vdupq_n_f16((__fp16)(1.0f - yfr_p[y]));
                    const uint8_t* sp = src_bgra + size_t(y) * src_pitch;
                    uint8_t* dp = dst_bgra + size_t(y) * dst_pitch;

                    if (raw_end > 0) copy_raw_prefix(sp, dp);

                    int x = x_enh_start;
                    for (; x + 8 <= x_enh_end; x += 8) {
                        uint8x8x4_t px = vld4_u8(sp + x * 4);
                        float16x8_t sb = vcvtq_f16_u16(vmovl_u8(px.val[0]));
                        float16x8_t sg = vcvtq_f16_u16(vmovl_u8(px.val[1]));
                        float16x8_t sr = vcvtq_f16_u16(vmovl_u8(px.val[2]));
                        float16x8_t sbs = vmulq_f16(sb, v_sqrtkj);
                        float16x8_t sgs = vmulq_f16(sg, v_sqrtkj);
                        float16x8_t srs = vmulq_f16(sr, v_sqrtkj);
                        float16x8_t pmax_s = vmaxq_f16(vmaxq_f16(sbs, sgs), srs);

                        float16x8_t v_fx = vld1q_f16(fx_ptr + x);
                        float16x8_t v_fx0 = vld1q_f16(fx0_ptr + x);

                        auto range8 = [&](const __fp16* pb, const __fp16* pg, const __fp16* pr) {
                            float16x8_t vpb = vld1q_f16(pb + x);
                            float16x8_t vpg = vld1q_f16(pg + x);
                            float16x8_t vpr = vld1q_f16(pr + x);
                            float16x8_t db = vsubq_f16(sbs, vpb);
                            float16x8_t dg = vsubq_f16(sgs, vpg);
                            float16x8_t dr = vsubq_f16(srs, vpr);
                            float16x8_t pmax = vmaxq_f16(pmax_s, vmaxq_f16(vmaxq_f16(vpb, vpg), vpr));
                            float16x8_t lden = vfmaq_f16(v_one, vmaxq_f16(v_lzero, vsubq_f16(pmax, v_lthr)), v_lslp);
                            float16x8_t lden2 = vmulq_f16(lden, lden);
                            float16x8_t denom = vfmaq_f16(vfmaq_f16(vfmaq_f16(lden2, db, db), dg, dg), dr, dr);
                            return vmulq_f16(lden2, fast_rcp_f16(denom));
                        };
                        float16x8_t r00 = range8(c0.lb.data(), c0.lg.data(), c0.lr.data());
                        float16x8_t r01 = range8(c0.hb.data(), c0.hg.data(), c0.hr.data());
                        float16x8_t r10 = range8(c1.lb.data(), c1.lg.data(), c1.lr.data());
                        float16x8_t r11 = range8(c1.hb.data(), c1.hg.data(), c1.hr.data());
                        float16x8_t w00 = vmulq_f16(vmulq_f16(v_fy0, v_fx0), r00);
                        float16x8_t w01 = vmulq_f16(vmulq_f16(v_fy0, v_fx),  r01);
                        float16x8_t w10 = vmulq_f16(vmulq_f16(v_fy,  v_fx0), r10);
                        float16x8_t w11 = vmulq_f16(vmulq_f16(v_fy,  v_fx),  r11);

                        float16x8_t wsum = vaddq_f16(vaddq_f16(w00, w01), vaddq_f16(w10, w11));
                        float16x8_t conf = vminq_f16(v_one, vmulq_f16(wsum, v_c35));
                        auto accum8 = [&](const __fp16* e0l, const __fp16* e0h,
                                          const __fp16* e1l, const __fp16* e1h) {
                            float16x8_t acc = vmulq_f16(vld1q_f16(e0l + x), w00);
                            acc = vfmaq_f16(acc, vld1q_f16(e0h + x), w01);
                            acc = vfmaq_f16(acc, vld1q_f16(e1l + x), w10);
                            return vfmaq_f16(acc, vld1q_f16(e1h + x), w11);
                        };
                        if (async_two_band) {
                            if (surf_lock > 0) {
                                float16x8_t r_best = vmaxq_f16(vmaxq_f16(r00, r01), vmaxq_f16(r10, r11));
                                float16x8_t r_att = (surf_lock >= 2) ? vmulq_f16(r_best, r_best) : r_best;
                                conf = vmulq_f16(conf, r_att);
                            }
                            const float16x8_t c_det = vmulq_f16(conf, vmulq_f16(vld1q_f16(amb_bx_h_.data() + x), v_by));
                            float16x8_t norm = fast_rcp_f16(vaddq_f16(wsum, v_eps));
                            float16x8_t eb = vmulq_f16(accum8(c0.elb.data(), c0.ehb.data(), c1.elb.data(), c1.ehb.data()), norm);
                            float16x8_t eg = vmulq_f16(accum8(c0.elg.data(), c0.ehg.data(), c1.elg.data(), c1.ehg.data()), norm);
                            float16x8_t er = vmulq_f16(accum8(c0.elr.data(), c0.ehr.data(), c1.elr.data(), c1.ehr.data()), norm);
                            if (surf_lock > 0) {
                                float16x8_t ey = vfmaq_f16(vfmaq_f16(vmulq_f16(eb, v_025), eg, v_050), er, v_025);
                                eb = vfmaq_f16(ey, vsubq_f16(eb, ey), c_det);
                                eg = vfmaq_f16(ey, vsubq_f16(eg, ey), c_det);
                                er = vfmaq_f16(ey, vsubq_f16(er, ey), c_det);
                            }
                            const float16x8_t ab = vfmaq_f16(vmulq_f16(vld1q_f16(ab0 + x), v_afy0), vld1q_f16(ab1 + x), v_afy);
                            const float16x8_t ag = vfmaq_f16(vmulq_f16(vld1q_f16(ag0 + x), v_afy0), vld1q_f16(ag1 + x), v_afy);
                            const float16x8_t ar = vfmaq_f16(vmulq_f16(vld1q_f16(ar0 + x), v_afy0), vld1q_f16(ar1 + x), v_afy);
                            const float16x8_t aw = vmulq_f16(v_async_amb, vsubq_f16(v_one, c_det));
                            px.val[0] = add_edit_u8(px.val[0], vfmaq_f16(vmulq_f16(eb, c_det), ab, aw), v_one);
                            px.val[1] = add_edit_u8(px.val[1], vfmaq_f16(vmulq_f16(eg, c_det), ag, aw), v_one);
                            px.val[2] = add_edit_u8(px.val[2], vfmaq_f16(vmulq_f16(er, c_det), ar, aw), v_one);
                        } else if (surf_lock > 0) {
                            // Surface Lock: gate by best-matching corner affinity r_best so 4 mismatched
                            // taps never falsely pass conf=1.0, and attenuate chroma by conf^2.
                            float16x8_t r_best = vmaxq_f16(vmaxq_f16(r00, r01), vmaxq_f16(r10, r11));
                            float16x8_t r_att = (surf_lock >= 2) ? vmulq_f16(r_best, r_best) : r_best;
                            conf = vmulq_f16(conf, r_att);
                            float16x8_t norm = fast_rcp_f16(vaddq_f16(wsum, v_eps));
                            float16x8_t eb = vmulq_f16(accum8(c0.elb.data(), c0.ehb.data(), c1.elb.data(), c1.ehb.data()), norm);
                            float16x8_t eg = vmulq_f16(accum8(c0.elg.data(), c0.ehg.data(), c1.elg.data(), c1.ehg.data()), norm);
                            float16x8_t er = vmulq_f16(accum8(c0.elr.data(), c0.ehr.data(), c1.elr.data(), c1.ehr.data()), norm);
                            float16x8_t ey = vfmaq_f16(vfmaq_f16(vmulq_f16(eb, v_025), eg, v_050), er, v_025);
                            const float16x8_t c_chr = cont_floor
                                ? ((surf_lock >= 2) ? vfmaq_f16(v_c20, conf, v_c80) : vfmaq_f16(v_c30, conf, v_c70))
                                : conf;
                            const float16x8_t c_eff = cont_floor ? vfmaq_f16(v_amb, conf, v_1mamb) : conf;
                            eb = vfmaq_f16(ey, vsubq_f16(eb, ey), c_chr);
                            eg = vfmaq_f16(ey, vsubq_f16(eg, ey), c_chr);
                            er = vfmaq_f16(ey, vsubq_f16(er, ey), c_chr);
                            px.val[0] = add_edit_u8(px.val[0], eb, c_eff);
                            px.val[1] = add_edit_u8(px.val[1], eg, c_eff);
                            px.val[2] = add_edit_u8(px.val[2], er, c_eff);
                        } else {
                            const float16x8_t c_eff = cont_floor ? vfmaq_f16(v_amb, conf, v_1mamb) : conf;
                            float16x8_t invw = vmulq_f16(c_eff, fast_rcp_f16(vaddq_f16(wsum, v_eps)));
                            px.val[0] = add_edit_u8(px.val[0], accum8(c0.elb.data(), c0.ehb.data(), c1.elb.data(), c1.ehb.data()), invw);
                            px.val[1] = add_edit_u8(px.val[1], accum8(c0.elg.data(), c0.ehg.data(), c1.elg.data(), c1.ehg.data()), invw);
                            px.val[2] = add_edit_u8(px.val[2], accum8(c0.elr.data(), c0.ehr.data(), c1.elr.data(), c1.ehr.data()), invw);
                        }
                        px.val[3] = v_alpha;
                        vst4_u8(dp + x * 4, px);
                    }
                    const float fy = yfr_p[y], fy0 = 1.0f - fy;
                    for (; x < x_enh_end; ++x) {
                        const int i = x * 4;
                        const float sb = float(sp[i + 0]), sg = float(sp[i + 1]), sr = float(sp[i + 2]);
                        const float sbs = sb * 0.02908872f, sgs = sg * 0.02908872f, srs = sr * 0.02908872f;
                        const float pmax_s = std::max(sbs, std::max(sgs, srs));
                        const float fx = xfr_p[x], fx0 = 1.0f - fx;
                        auto rf = [&](float pb, float pg, float pr) {
                            const float db = sbs - pb, dg = sgs - pg, dr = srs - pr;
                            const float pmax = std::max(pmax_s, std::max(pb, std::max(pg, pr)));
                            const float lden = 1.0f + 0.12135597f * std::max(0.0f, pmax - 1.8540496f);
                            const float lden2 = lden * lden;
                            return lden2 / (lden2 + db * db + dg * dg + dr * dr);
                        };
                        const float r00 = rf(float(c0.lb[x]), float(c0.lg[x]), float(c0.lr[x]));
                        const float r01 = rf(float(c0.hb[x]), float(c0.hg[x]), float(c0.hr[x]));
                        const float r10 = rf(float(c1.lb[x]), float(c1.lg[x]), float(c1.lr[x]));
                        const float r11 = rf(float(c1.hb[x]), float(c1.hg[x]), float(c1.hr[x]));
                        const float w00 = fy0 * fx0 * r00;
                        const float w01 = fy0 * fx  * r01;
                        const float w10 = fy  * fx0 * r10;
                        const float w11 = fy  * fx  * r11;
                        const float wsum = w00 + w01 + w10 + w11;
                        float conf = std::min(1.0f, wsum * 3.5f);
                        const float norm = 1.0f / (wsum + 1e-6f);
                        float eb = (float(c0.elb[x])*w00 + float(c0.ehb[x])*w01 + float(c1.elb[x])*w10 + float(c1.ehb[x])*w11) * norm;
                        float eg = (float(c0.elg[x])*w00 + float(c0.ehg[x])*w01 + float(c1.elg[x])*w10 + float(c1.ehg[x])*w11) * norm;
                        float er = (float(c0.elr[x])*w00 + float(c0.ehr[x])*w01 + float(c1.elr[x])*w10 + float(c1.ehr[x])*w11) * norm;
                        if (async_two_band) {
                            if (surf_lock > 0) {
                                const float r_best = std::max({r00, r01, r10, r11});
                                conf *= (surf_lock >= 2) ? (r_best * r_best) : r_best;
                            }
                            const float c_det = conf * amb_bx_[size_t(x)] * by_f;
                            if (surf_lock > 0) {
                                const float ey = 0.25f * eb + 0.50f * eg + 0.25f * er;
                                eb = ey + (eb - ey) * c_det;
                                eg = ey + (eg - ey) * c_det;
                                er = ey + (er - ey) * c_det;
                            }
                            const float ab = float(ab0[x]) * afy0 + float(ab1[x]) * afy;
                            const float ag = float(ag0[x]) * afy0 + float(ag1[x]) * afy;
                            const float ar = float(ar0[x]) * afy0 + float(ar1[x]) * afy;
                            const float aw = async_amb_k * (1.0f - c_det);
                            dp[i + 0] = add_edit_scalar(sb, eb * c_det + ab * aw);
                            dp[i + 1] = add_edit_scalar(sg, eg * c_det + ag * aw);
                            dp[i + 2] = add_edit_scalar(sr, er * c_det + ar * aw);
                        } else {
                            if (surf_lock > 0) {
                                const float r_best = std::max({r00, r01, r10, r11});
                                conf *= (surf_lock >= 2) ? (r_best * r_best) : r_best;
                                const float c_chr = cont_floor
                                    ? ((surf_lock >= 2) ? (0.20f + 0.80f * conf) : (0.30f + 0.70f * conf))
                                    : conf;
                                const float ey = 0.25f * eb + 0.50f * eg + 0.25f * er;
                                eb = ey + (eb - ey) * c_chr;
                                eg = ey + (eg - ey) * c_chr;
                                er = ey + (er - ey) * c_chr;
                            }
                            const float c_eff = cont_floor ? (k_amb_f + (1.0f - k_amb_f) * conf) : conf;
                            dp[i + 0] = add_edit_scalar(sb, eb * c_eff);
                            dp[i + 1] = add_edit_scalar(sg, eg * c_eff);
                            dp[i + 2] = add_edit_scalar(sr, er * c_eff);
                        }
                        dp[i + 3] = 255;
                    }
                    if (raw_end > 0) paint_split_line(sp, dp);
                    if (pv_post) post_view->apply_row_neon(y, src_w_, sp, dp, split_x, &hud_proxy_view);
                }
            }
#if defined(__aarch64__)
            __builtin_arm_dmb(15); // dmb sy: drain ARM64 write-combining stores before D3D11 Unmap + CopyResource
#endif
        });
    }

    // 16-bit scRGB FP16 (RGBA16F) Rolling-2-Row NEON Compositor:
    //   - Preserves uncapped HDR specular highlights (1,000-10,000+ nits) and negative Rec.2020 WCG primaries.
    //   - 0-ULP identity when neural delta is zero.
    //   - Shares rolling-2-row FP16 cache, Surface Lock, Fast Bilinear / Native 4-tap RGB-JBU, LocalMotion,
    //     sub-cell pan, ImageTuning, Split Wipe, Neural Loupe, X-Ray, and HUD Guard.
    void compose_arrays_rgba16f(const float* edit_ptr, const float* proxy_ptr,
                                const uint8_t* src_f16, int src_pitch,
                                uint8_t* dst_f16, int dst_pitch,
                                float strength_scale, float boost, bool edge_aware_jbu,
                                int shift_dx, int shift_dy,
                                hexen_hdr::HdrSurfaceParams hdr,
                                returnal_fast::ThreadPool& pool, int split_x = 0,
                                const overlay_extras::OverlayPostView* post_view = nullptr,
                                const LocalMotion* motion = nullptr,
                                float sub_dx = 0.0f, float sub_dy = 0.0f,
                                AsyncComposeOpts async_opts = {}) const {
        const bool tuned = post_view && post_view->image.active();
        const int surf_lock = post_view ? std::clamp(post_view->surface_lock, 0, 2) : 0;
        const float* cur_hud_proxy = (async_opts.cur_proxy &&
            async_opts.cur_proxy_size == size_t(grid_w_) * size_t(grid_h_) * 3)
            ? async_opts.cur_proxy
            : proxy_ptr;
        const overlay_extras::OverlayPostView::HudProxyView hud_proxy_view{
            cur_hud_proxy, grid_w_, grid_h_, fit_w_, fit_h_, off_x_, off_y_, src_w_, src_h_
        };
        const bool async_amb_only = async_opts.enabled && async_opts.ambient_only;
        if (async_amb_only || !async_opts.enabled) reset_async_display_history();
        const float async_amb_k = std::clamp(async_opts.ambient_weight, 0.0f, 1.0f);
        bool async_two_band = async_opts.enabled && !async_opts.ambient_only;
        if (async_two_band && async_opts.cur_proxy &&
            async_opts.cur_proxy_size == size_t(grid_w_) * size_t(grid_h_) * 3) {
            if (build_async_two_band_grid(edit_ptr, proxy_ptr, async_opts.cur_proxy,
                                          shift_dx, shift_dy, sub_dx, sub_dy, motion,
                                          surf_lock, async_amb_k, pool)) {
                edit_ptr = async_edit_buf_.data();
                proxy_ptr = async_proxy_buf_.data();
                shift_dx = 0; shift_dy = 0;
                sub_dx = 0.0f; sub_dy = 0.0f;
                motion = nullptr;
            }
            async_two_band = false;
        }
        const bool need_amb_rows = async_amb_only || async_two_band;
        const size_t row_pitch = size_t(grid_w_) * 4 + 32;
        if (tuned && !async_amb_only) tuned_rows_.resize(size_t(pool.size()) * row_pitch);
        // strength_scale arrives in SDR [0..255] units (255 == 100%); edit_grid is in perceptual [0..1] units.
        const float edit_gain = (strength_scale * (1.0f / 255.0f)) * boost;
        const float ws = std::max(0.5f, hdr.sdr_white_scale);
        const float iws = 1.0f / ws;
        const int pad_w = (src_w_ + 7) & ~7;
        const bool pv_full = (post_view != nullptr && post_view->needs_full_row_enhance());
        const bool pv_post = (post_view != nullptr && post_view->has_post_pass());
        const int raw_end = !pv_full && split_x > 0 && split_x < src_w_ ? split_x : 0;
        const bool clip_loupe = post_view && post_view->split_mode == 5 &&
                                post_view->xray_mode == 0 && !post_view->hud_guard;
        const int x_enh_end = clip_loupe
            ? std::min(src_w_, (std::clamp(post_view->cursor_x + post_view->loupe_half + 1, 0, src_w_) + 7) & ~7)
            : src_w_;
        const int x_enh_start = clip_loupe
            ? (std::clamp(post_view->cursor_x - post_view->loupe_half, 0, src_w_) & ~7)
            : (raw_end & ~7);

        auto copy_raw_prefix = [raw_end](const uint8_t* sp, uint8_t* dp) {
            if (raw_end <= 0) return;
            overlay_extras::OverlayPostView::copy_raw_opaque_span_rgba16f(sp, dp, 0, raw_end);
        };
        auto paint_split_line = [raw_end, ws, this](const uint8_t* sp, uint8_t* dp) {
            if (raw_end <= 0) return;
            const int x0 = raw_end & ~7;
            if (x0 < raw_end) overlay_extras::OverlayPostView::copy_raw_opaque_span_rgba16f(sp, dp, x0, raw_end);
            if (raw_end - 1 >= 0) overlay_extras::OverlayPostView::write_rgba16f_pixel(dp, raw_end - 1, 0.007f * ws, 0.009f * ws, 0.015f * ws);
            if (raw_end < src_w_) overlay_extras::OverlayPostView::write_rgba16f_pixel(dp, raw_end,     0.085f * ws, 0.700f * ws, 1.000f * ws);
        };

        const bool use_jbu = edge_aware_jbu || (surf_lock == 2);
        const bool use_fast_host = fast_host_pipeline_;
        if (use_fast_host || need_amb_rows) {
            const size_t n_bands = size_t(std::max(1, pool.size()));
            if (compose_scratches_.size() < n_bands) compose_scratches_.resize(n_bands);
            for (size_t b = 0; b < n_bands; ++b) {
                if (use_fast_host && !async_amb_only) {
                    if (!use_jbu) compose_scratches_[b].ensure_fast(pad_w);
                    else compose_scratches_[b].ensure_native(pad_w);
                }
                if (need_amb_rows) compose_scratches_[b].ensure_amb(pad_w);
            }
        }

        const bool use_sub_x = !foveated_grid_ && (std::fabs(sub_dx) >= 1e-4f);
        const bool use_sub_y = !foveated_grid_ && (std::fabs(sub_dy) >= 1e-4f);
        if (use_sub_x) {
            init_axis(grid_w_, src_w_, float(off_x_) - (float(shift_dx) + sub_dx), float(fit_w_),
                      xsh_lo_, xsh_hi_, xsh_frac_);
            xsh_frac0_.resize(src_w_);
            xsh_frac_h_.assign(size_t(pad_w), (__fp16)0.0f);
            xsh_frac0_h_.assign(size_t(pad_w), (__fp16)1.0f);
            for (int x = 0; x < src_w_; ++x) {
                const float f = xsh_frac_[x];
                xsh_frac0_[x] = 1.0f - f;
                xsh_frac_h_[x] = (__fp16)f;
                xsh_frac0_h_[x] = (__fp16)(1.0f - f);
            }
        }
        if (use_sub_y) {
            init_axis(grid_h_, src_h_, float(off_y_) - (float(shift_dy) + sub_dy), float(fit_h_),
                      ysh_lo_, ysh_hi_, ysh_frac_);
        }
        const int* xlo_p = use_sub_x ? xsh_lo_.data() : xnat_lo_.data();
        const int* xhi_p = use_sub_x ? xsh_hi_.data() : xnat_hi_.data();
        const float* xfr_p = use_sub_x ? xsh_frac_.data() : xnat_frac_.data();
        const float* xfr0_p = use_sub_x ? xsh_frac0_.data() : xnat_frac0_.data();
        const __fp16* xfrh_p = use_sub_x ? xsh_frac_h_.data() : xnat_frac_h_.data();
        const __fp16* xfr0h_p = use_sub_x ? xsh_frac0_h_.data() : xnat_frac0_h_.data();
        const int* ylo_p = use_sub_y ? ysh_lo_.data() : ynat_lo_.data();
        const int* yhi_p = use_sub_y ? ysh_hi_.data() : ynat_hi_.data();
        const float* yfr_p = use_sub_y ? ysh_frac_.data() : ynat_frac_.data();
        const int eff_dx = use_sub_x ? 0 : shift_dx;
        const int eff_dy = use_sub_y ? 0 : shift_dy;

        if (use_fast_host && !async_amb_only) {
            if (use_jbu) prepare_native_columns(xlo_p, xhi_p, eff_dx, x_enh_start, x_enh_end);
            else prepare_compose_columns(xlo_p, xhi_p, eff_dx, x_enh_start, x_enh_end);
        }
        if (need_amb_rows) {
            ensure_ambient_grid(edit_ptr, post_view, pool);
            prepare_async_axes(pad_w, shift_dx, shift_dy, sub_dx, sub_dy,
                               xlo_p, xfr_p, eff_dx, ylo_p, yfr_p, eff_dy, async_amb_only);
        }

        pool.compose_rows(src_h_, [&](int band, int y0, int y1) {
            if (clip_loupe) {
                auto raw_row = [&](int y) {
                    post_view->apply_row_rgba16f(y, src_w_, src_f16 + size_t(y) * size_t(src_pitch),
                                                 dst_f16 + size_t(y) * size_t(dst_pitch), split_x, ws);
                };
                const int hh = overlay_extras::SpeedHex::height(post_view->loupe_half);
                while (y0 < y1 && y0 < post_view->cursor_y - hh) raw_row(y0++);
                while (y0 < y1 && y1 - 1 > post_view->cursor_y + hh) raw_row(--y1);
            }
            if (y0 >= y1) return;
            auto edit_row = [&](int gy, const float* proxy) -> const float* {
                if (!tuned) return motion ? motion->row(edit_ptr, gy, grid_w_ * 3, false)
                                          : edit_ptr + size_t(gy) * grid_w_ * 3;
                float* dst = tuned_rows_.data() + size_t(band) * row_pitch;
                tune_row(edit_ptr, proxy, motion, gy, post_view->image, dst);
                return dst;
            };

            const float16x8_t v_ws  = vdupq_n_f16((__fp16)ws);
            const float16x8_t v_iws = vdupq_n_f16((__fp16)iws);
            const float16x8_t v_one = vdupq_n_f16((__fp16)1.0f);
            const float16x8_t v_zero = vdupq_n_f16((__fp16)0.0f);
            const float16x8_t v_025 = vdupq_n_f16((__fp16)0.25f);
            const float16x8_t v_050 = vdupq_n_f16((__fp16)0.50f);

            __fp16 *h_ab_ptr = nullptr, *h_ag_ptr = nullptr, *h_ar_ptr = nullptr;
            int cached_ay[2] = {-1, -1};
            if (need_amb_rows) {
                ComposeBandScratch& bs = compose_scratches_[size_t(band)];
                h_ab_ptr = bs.h_ab.data(); h_ag_ptr = bs.h_ag.data(); h_ar_ptr = bs.h_ar.data();
            }
            auto fill_arow = [&](int slot, int ay) {
                cached_ay[slot] = ay;
                const float* arow = amb_cache_.rgb.data() + size_t(ay) * size_t(amb_cache_.w) * 3;
                __fp16* dar = h_ar_ptr + size_t(slot) * pad_w;
                __fp16* dag = h_ag_ptr + size_t(slot) * pad_w;
                __fp16* dab = h_ab_ptr + size_t(slot) * pad_w;
                const int* axlo = amb_xlo_.data();
                const int* axhi = amb_xhi_.data();
                const float* afx = amb_xfr_.data();
                const float* afx0 = amb_xfr0_.data();
                for (int x = x_enh_start; x < x_enh_end; ++x) {
                    const int al = axlo[x] * 3, ah = axhi[x] * 3;
                    const float fx = afx[x], fx0 = afx0[x];
                    dar[x] = (__fp16)((arow[al + 0] * fx0 + arow[ah + 0] * fx) * edit_gain);
                    dag[x] = (__fp16)((arow[al + 1] * fx0 + arow[ah + 1] * fx) * edit_gain);
                    dab[x] = (__fp16)((arow[al + 2] * fx0 + arow[ah + 2] * fx) * edit_gain);
                }
            };
            auto fetch_arows = [&](int y, int& sa_lo, int& sa_hi) {
                const int ayl = amb_ylo_[size_t(y)];
                const int ayh = amb_yhi_[size_t(y)];
                if (ayl == ayh) {
                    if (cached_ay[0] == ayl) { sa_lo = sa_hi = 0; }
                    else if (cached_ay[1] == ayl) { sa_lo = sa_hi = 1; }
                    else { fill_arow(0, ayl); sa_lo = sa_hi = 0; }
                } else {
                    sa_lo = (cached_ay[0] == ayl) ? 0 : (cached_ay[1] == ayl ? 1 : -1);
                    sa_hi = (cached_ay[0] == ayh) ? 0 : (cached_ay[1] == ayh ? 1 : -1);
                    if (sa_lo < 0) { sa_lo = (sa_hi == 0) ? 1 : 0; fill_arow(sa_lo, ayl); }
                    if (sa_hi < 0) { sa_hi = 1 - sa_lo; fill_arow(sa_hi, ayh); }
                }
            };

            if (async_amb_only) {
                for (int y = y0; y < y1; ++y) {
                    int sa_lo = 0, sa_hi = 1;
                    fetch_arows(y, sa_lo, sa_hi);
                    const float afy = amb_yfr_[size_t(y)], afy0 = 1.0f - afy;
                    const float16x8_t v_afy = vdupq_n_f16((__fp16)afy);
                    const float16x8_t v_afy0 = vdupq_n_f16((__fp16)afy0);
                    const __fp16 *ab0 = h_ab_ptr + size_t(sa_lo) * pad_w, *ab1 = h_ab_ptr + size_t(sa_hi) * pad_w;
                    const __fp16 *ag0 = h_ag_ptr + size_t(sa_lo) * pad_w, *ag1 = h_ag_ptr + size_t(sa_hi) * pad_w;
                    const __fp16 *ar0 = h_ar_ptr + size_t(sa_lo) * pad_w, *ar1 = h_ar_ptr + size_t(sa_hi) * pad_w;
                    const uint8_t* sp = src_f16 + size_t(y) * size_t(src_pitch);
                    uint8_t* dp = dst_f16 + size_t(y) * size_t(dst_pitch);
                    const __fp16* spf = reinterpret_cast<const __fp16*>(sp);
                    __fp16* dpf = reinterpret_cast<__fp16*>(dp);
                    if (raw_end > 0) copy_raw_prefix(sp, dp);
                    int x = x_enh_start;
#if defined(__aarch64__)
                    for (; x + 8 <= x_enh_end; x += 8) {
                        float16x8x4_t px = vld4q_f16(spf + x * 4);
                        const float16x8_t pr01 = hexen_hdr::scrgb_to_perceptual_01_f16(px.val[0], v_iws);
                        const float16x8_t pg01 = hexen_hdr::scrgb_to_perceptual_01_f16(px.val[1], v_iws);
                        const float16x8_t pb01 = hexen_hdr::scrgb_to_perceptual_01_f16(px.val[2], v_iws);
                        const float16x8_t ar = vfmaq_f16(vmulq_f16(vld1q_f16(ar0 + x), v_afy0), vld1q_f16(ar1 + x), v_afy);
                        const float16x8_t ag = vfmaq_f16(vmulq_f16(vld1q_f16(ag0 + x), v_afy0), vld1q_f16(ag1 + x), v_afy);
                        const float16x8_t ab = vfmaq_f16(vmulq_f16(vld1q_f16(ab0 + x), v_afy0), vld1q_f16(ab1 + x), v_afy);
                        float16x8_t out_r, out_g, out_b;
                        hexen_hdr::apply_edit_scrgb_f16(px.val[0], px.val[1], px.val[2],
                                                        pr01, pg01, pb01, ar, ag, ab,
                                                        v_ws, v_iws, out_r, out_g, out_b);
                        px.val[0] = out_r; px.val[1] = out_g; px.val[2] = out_b; px.val[3] = v_one;
                        vst4q_f16(dpf + x * 4, px);
                    }
#endif
                    for (; x < x_enh_end; ++x) {
                        const int o = x * 4;
                        const float Lr = float(spf[o + 0]), Lg = float(spf[o + 1]), Lb = float(spf[o + 2]);
                        const float pr01 = hexen_hdr::scrgb_to_perceptual_01(Lr, iws);
                        const float pg01 = hexen_hdr::scrgb_to_perceptual_01(Lg, iws);
                        const float pb01 = hexen_hdr::scrgb_to_perceptual_01(Lb, iws);
                        const float ar = float(ar0[x]) * afy0 + float(ar1[x]) * afy;
                        const float ag = float(ag0[x]) * afy0 + float(ag1[x]) * afy;
                        const float ab = float(ab0[x]) * afy0 + float(ab1[x]) * afy;
                        float out_r, out_g, out_b;
                        hexen_hdr::apply_edit_scrgb_scalar(Lr, Lg, Lb, pr01, pg01, pb01,
                                                           ar, ag, ab, ws, iws, out_r, out_g, out_b);
                        dpf[o + 0] = (__fp16)out_r;
                        dpf[o + 1] = (__fp16)out_g;
                        dpf[o + 2] = (__fp16)out_b;
                        dpf[o + 3] = (__fp16)1.0f;
                    }
                    if (raw_end > 0) paint_split_line(sp, dp);
                    if (pv_post) post_view->apply_row_rgba16f(y, src_w_, sp, dp, split_x, ws, &hud_proxy_view);
                }
            } else if (!use_jbu) {
                std::vector<__fp16> local_pb, local_pg, local_pr, local_eb, local_eg, local_er;
                __fp16 *h_pb_ptr, *h_pg_ptr, *h_pr_ptr, *h_eb_ptr, *h_eg_ptr, *h_er_ptr;
                if (use_fast_host) {
                    ComposeBandScratch& bs = compose_scratches_[size_t(band)];
                    h_pb_ptr = bs.h_pb.data(); h_pg_ptr = bs.h_pg.data(); h_pr_ptr = bs.h_pr.data();
                    h_eb_ptr = bs.h_eb.data(); h_eg_ptr = bs.h_eg.data(); h_er_ptr = bs.h_er.data();
                } else {
                    const size_t n2 = size_t(2) * size_t(pad_w);
                    local_pb.resize(n2); local_pg.resize(n2); local_pr.resize(n2);
                    local_eb.resize(n2); local_eg.resize(n2); local_er.resize(n2);
                    h_pb_ptr = local_pb.data(); h_pg_ptr = local_pg.data(); h_pr_ptr = local_pr.data();
                    h_eb_ptr = local_eb.data(); h_eg_ptr = local_eg.data(); h_er_ptr = local_er.data();
                }
                int cached_gy[2] = {-1, -1};

                auto fill_hrow = [&](int slot, int gy) {
                    cached_gy[slot] = gy;
                    const float* prow = motion ? motion->row(proxy_ptr, gy, grid_w_ * 3, true) : proxy_ptr + size_t(gy) * grid_w_ * 3;
                    const float* erow = edit_row(gy, prow);
                    __fp16* dpb = h_pb_ptr + size_t(slot) * pad_w;
                    __fp16* dpg = h_pg_ptr + size_t(slot) * pad_w;
                    __fp16* dpr = h_pr_ptr + size_t(slot) * pad_w;
                    __fp16* deb = h_eb_ptr + size_t(slot) * pad_w;
                    __fp16* deg = h_eg_ptr + size_t(slot) * pad_w;
                    __fp16* der = h_er_ptr + size_t(slot) * pad_w;
                    const int max_g = grid_w_ - 1;
                    if (use_fast_host) {
                        const float32x4_t v_255_f = vdupq_n_f32(255.0f);
                        const float32x4_t v_eg_f  = vdupq_n_f32(edit_gain);
                        int x = x_enh_start;
                        for (; x + 4 <= x_enh_end; x += 4) {
                            const auto& group = compose_columns_[x / 4];
                            const float32x4_t vfx  = vld1q_f32(xfr_p + x);
                            const float32x4_t vfx0 = vld1q_f32(xfr0_p + x);
                            if (group.offset >= 0) {
                                auto lerp = [&](float32x4_t rgb, float32x4_t scale) {
                                    const auto table = vreinterpretq_u8_f32(rgb);
                                    const auto a = vreinterpretq_f32_u8(vqtbl1q_u8(table, group.lo));
                                    const auto b = vreinterpretq_f32_u8(vqtbl1q_u8(table, group.hi));
                                    return vcvt_f16_f32(vmulq_f32(vaddq_f32(vmulq_f32(a, vfx0), vmulq_f32(b, vfx)), scale));
                                };
                                const auto p = vld3q_f32(prow + group.offset);
                                const auto e = vld3q_f32(erow + group.offset);
                                vst1_f16(dpr + x, lerp(p.val[0], v_255_f));
                                vst1_f16(dpg + x, lerp(p.val[1], v_255_f));
                                vst1_f16(dpb + x, lerp(p.val[2], v_255_f));
                                vst1_f16(der + x, lerp(e.val[0], v_eg_f));
                                vst1_f16(deg + x, lerp(e.val[1], v_eg_f));
                                vst1_f16(deb + x, lerp(e.val[2], v_eg_f));
                            } else {
                                float plr[4], phr[4], plg[4], phg[4], plb[4], phb[4];
                                float elr[4], ehr[4], elg[4], ehg[4], elb[4], ehb[4];
                                for (int i = 0; i < 4; ++i) {
                                    const int xl = std::clamp(xlo_p[x + i] - eff_dx, 0, max_g);
                                    const int xh = std::clamp(xhi_p[x + i] - eff_dx, 0, max_g);
                                    plr[i] = prow[xl * 3 + 0]; phr[i] = prow[xh * 3 + 0];
                                    plg[i] = prow[xl * 3 + 1]; phg[i] = prow[xh * 3 + 1];
                                    plb[i] = prow[xl * 3 + 2]; phb[i] = prow[xh * 3 + 2];
                                    elr[i] = erow[xl * 3 + 0]; ehr[i] = erow[xh * 3 + 0];
                                    elg[i] = erow[xl * 3 + 1]; ehg[i] = erow[xh * 3 + 1];
                                    elb[i] = erow[xl * 3 + 2]; ehb[i] = erow[xh * 3 + 2];
                                }
                                auto lerp4_g = [&](const float* a, const float* b, float32x4_t vsc) {
                                    return vcvt_f16_f32(vmulq_f32(vaddq_f32(vmulq_f32(vld1q_f32(a), vfx0),
                                                                            vmulq_f32(vld1q_f32(b), vfx)), vsc));
                                };
                                vst1_f16(dpr + x, lerp4_g(plr, phr, v_255_f));
                                vst1_f16(dpg + x, lerp4_g(plg, phg, v_255_f));
                                vst1_f16(dpb + x, lerp4_g(plb, phb, v_255_f));
                                vst1_f16(der + x, lerp4_g(elr, ehr, v_eg_f));
                                vst1_f16(deg + x, lerp4_g(elg, ehg, v_eg_f));
                                vst1_f16(deb + x, lerp4_g(elb, ehb, v_eg_f));
                            }
                        }
                        for (; x < x_enh_end; ++x) {
                            const int xl = std::clamp(xlo_p[x] - eff_dx, 0, max_g);
                            const int xh = std::clamp(xhi_p[x] - eff_dx, 0, max_g);
                            const float fx = xfr_p[x], fx0 = xfr0_p[x];
                            dpr[x] = (__fp16)((prow[xl * 3 + 0] * fx0 + prow[xh * 3 + 0] * fx) * 255.0f);
                            dpg[x] = (__fp16)((prow[xl * 3 + 1] * fx0 + prow[xh * 3 + 1] * fx) * 255.0f);
                            dpb[x] = (__fp16)((prow[xl * 3 + 2] * fx0 + prow[xh * 3 + 2] * fx) * 255.0f);
                            der[x] = (__fp16)((erow[xl * 3 + 0] * fx0 + erow[xh * 3 + 0] * fx) * edit_gain);
                            deg[x] = (__fp16)((erow[xl * 3 + 1] * fx0 + erow[xh * 3 + 1] * fx) * edit_gain);
                            deb[x] = (__fp16)((erow[xl * 3 + 2] * fx0 + erow[xh * 3 + 2] * fx) * edit_gain);
                        }
                        return;
                    }
                    for (int x = x_enh_start; x < x_enh_end; ++x) {
                        const int xl = std::clamp(xlo_p[x] - eff_dx, 0, max_g);
                        const int xh = std::clamp(xhi_p[x] - eff_dx, 0, max_g);
                        const float fx = xfr_p[x], fx0 = 1.0f - fx;
                        dpr[x] = (__fp16)((prow[xl * 3 + 0] * fx0 + prow[xh * 3 + 0] * fx) * 255.0f);
                        dpg[x] = (__fp16)((prow[xl * 3 + 1] * fx0 + prow[xh * 3 + 1] * fx) * 255.0f);
                        dpb[x] = (__fp16)((prow[xl * 3 + 2] * fx0 + prow[xh * 3 + 2] * fx) * 255.0f);
                        der[x] = (__fp16)((erow[xl * 3 + 0] * fx0 + erow[xh * 3 + 0] * fx) * edit_gain);
                        deg[x] = (__fp16)((erow[xl * 3 + 1] * fx0 + erow[xh * 3 + 1] * fx) * edit_gain);
                        deb[x] = (__fp16)((erow[xl * 3 + 2] * fx0 + erow[xh * 3 + 2] * fx) * edit_gain);
                    }
                };

                const float dead_f = 16.0f;
                const float k_f = 0.0028f;
                const float16x8_t v_dead  = vdupq_n_f16((__fp16)dead_f);
                const float16x8_t v_sqrtk = vdupq_n_f16((__fp16)0.052915026f);
                const float16x8_t v_255   = vdupq_n_f16((__fp16)255.0f);
                const bool cont_floor = anti_flicker_temporal_ && !async_two_band;
                const float k_amb_f = cont_floor ? ((surf_lock >= 2) ? 0.45f : (surf_lock == 1 ? 0.68f : 0.78f)) : 0.0f;
                const float16x8_t v_amb = vdupq_n_f16((__fp16)k_amb_f);
                const float16x8_t v_1mamb = vdupq_n_f16((__fp16)(1.0f - k_amb_f));
                const float16x8_t v_async_amb = vdupq_n_f16((__fp16)async_amb_k);
                const float16x8_t v_c20 = vdupq_n_f16((__fp16)0.20f);
                const float16x8_t v_c80 = vdupq_n_f16((__fp16)0.80f);
                const float16x8_t v_c30 = vdupq_n_f16((__fp16)0.30f);
                const float16x8_t v_c105 = vdupq_n_f16((__fp16)1.05f);
                const float16x8_t v_c135 = vdupq_n_f16((__fp16)1.35f);

                for (int y = y0; y < y1; ++y) {
                    const int yl = std::clamp(ylo_p[y] - eff_dy, 0, grid_h_ - 1);
                    const int yh = std::clamp(yhi_p[y] - eff_dy, 0, grid_h_ - 1);
                    int s_lo = 0, s_hi = 1;
                    if (yl == yh) {
                        if (cached_gy[0] == yl) { s_lo = s_hi = 0; }
                        else if (cached_gy[1] == yl) { s_lo = s_hi = 1; }
                        else { fill_hrow(0, yl); s_lo = s_hi = 0; }
                    } else {
                        s_lo = (cached_gy[0] == yl) ? 0 : (cached_gy[1] == yl ? 1 : -1);
                        s_hi = (cached_gy[0] == yh) ? 0 : (cached_gy[1] == yh ? 1 : -1);
                        if (s_lo < 0) { s_lo = (s_hi == 0) ? 1 : 0; fill_hrow(s_lo, yl); }
                        if (s_hi < 0) { s_hi = 1 - s_lo; fill_hrow(s_hi, yh); }
                    }
                    int sa_lo = 0, sa_hi = 0;
                    if (async_two_band) fetch_arows(y, sa_lo, sa_hi);
                    const float afy = async_two_band ? amb_yfr_[size_t(y)] : 0.0f;
                    const float afy0 = 1.0f - afy;
                    const float by_f = async_two_band ? amb_by_[size_t(y)] : 1.0f;
                    const float16x8_t v_afy = vdupq_n_f16((__fp16)afy);
                    const float16x8_t v_afy0 = vdupq_n_f16((__fp16)afy0);
                    const float16x8_t v_by = vdupq_n_f16((__fp16)by_f);
                    const __fp16 *ab0 = async_two_band ? (h_ab_ptr + size_t(sa_lo) * pad_w) : nullptr;
                    const __fp16 *ab1 = async_two_band ? (h_ab_ptr + size_t(sa_hi) * pad_w) : nullptr;
                    const __fp16 *ag0 = async_two_band ? (h_ag_ptr + size_t(sa_lo) * pad_w) : nullptr;
                    const __fp16 *ag1 = async_two_band ? (h_ag_ptr + size_t(sa_hi) * pad_w) : nullptr;
                    const __fp16 *ar0 = async_two_band ? (h_ar_ptr + size_t(sa_lo) * pad_w) : nullptr;
                    const __fp16 *ar1 = async_two_band ? (h_ar_ptr + size_t(sa_hi) * pad_w) : nullptr;
                    const float16x8_t v_fy  = vdupq_n_f16((__fp16)yfr_p[y]);
                    const float16x8_t v_fy0 = vdupq_n_f16((__fp16)(1.0f - yfr_p[y]));
                    const __fp16 *pb0 = h_pb_ptr + size_t(s_lo) * pad_w, *pb1 = h_pb_ptr + size_t(s_hi) * pad_w;
                    const __fp16 *pg0 = h_pg_ptr + size_t(s_lo) * pad_w, *pg1 = h_pg_ptr + size_t(s_hi) * pad_w;
                    const __fp16 *pr0 = h_pr_ptr + size_t(s_lo) * pad_w, *pr1 = h_pr_ptr + size_t(s_hi) * pad_w;
                    const __fp16 *eb0 = h_eb_ptr + size_t(s_lo) * pad_w, *eb1 = h_eb_ptr + size_t(s_hi) * pad_w;
                    const __fp16 *eg0 = h_eg_ptr + size_t(s_lo) * pad_w, *eg1 = h_eg_ptr + size_t(s_hi) * pad_w;
                    const __fp16 *er0 = h_er_ptr + size_t(s_lo) * pad_w, *er1 = h_er_ptr + size_t(s_hi) * pad_w;
                    const uint8_t* sp = src_f16 + size_t(y) * size_t(src_pitch);
                    uint8_t* dp = dst_f16 + size_t(y) * size_t(dst_pitch);
                    const __fp16* spf = reinterpret_cast<const __fp16*>(sp);
                    __fp16* dpf = reinterpret_cast<__fp16*>(dp);

                    if (raw_end > 0) copy_raw_prefix(sp, dp);

                    int x = x_enh_start;
#if defined(__aarch64__)
                    for (; x + 8 <= x_enh_end; x += 8) {
                        float16x8x4_t px = vld4q_f16(spf + x * 4);
                        const float16x8_t pr01 = hexen_hdr::scrgb_to_perceptual_01_f16(px.val[0], v_iws);
                        const float16x8_t pg01 = hexen_hdr::scrgb_to_perceptual_01_f16(px.val[1], v_iws);
                        const float16x8_t pb01 = hexen_hdr::scrgb_to_perceptual_01_f16(px.val[2], v_iws);
                        const float16x8_t sr = vmulq_f16(pr01, v_255);
                        const float16x8_t sg = vmulq_f16(pg01, v_255);
                        const float16x8_t sb = vmulq_f16(pb01, v_255);

                        const float16x8_t pr = vfmaq_f16(vmulq_f16(vld1q_f16(pr0 + x), v_fy0), vld1q_f16(pr1 + x), v_fy);
                        const float16x8_t pg = vfmaq_f16(vmulq_f16(vld1q_f16(pg0 + x), v_fy0), vld1q_f16(pg1 + x), v_fy);
                        const float16x8_t pb = vfmaq_f16(vmulq_f16(vld1q_f16(pb0 + x), v_fy0), vld1q_f16(pb1 + x), v_fy);

                        const float16x8_t d = vmaxq_f16(vsubq_f16(vaddq_f16(vaddq_f16(vabdq_f16(sb, pb), vabdq_f16(sg, pg)),
                                                                            vabdq_f16(sr, pr)), v_dead), v_zero);
                        const float16x8_t ds = vmulq_f16(d, v_sqrtk);
                        const float16x8_t c = fast_rcp_f16(vfmaq_f16(v_one, ds, ds));

                        float16x8_t er = vfmaq_f16(vmulq_f16(vld1q_f16(er0 + x), v_fy0), vld1q_f16(er1 + x), v_fy);
                        float16x8_t eg = vfmaq_f16(vmulq_f16(vld1q_f16(eg0 + x), v_fy0), vld1q_f16(eg1 + x), v_fy);
                        float16x8_t eb = vfmaq_f16(vmulq_f16(vld1q_f16(eb0 + x), v_fy0), vld1q_f16(eb1 + x), v_fy);
                        float16x8_t dpr, dpg, dpb;
                        if (async_two_band) {
                            const float16x8_t c_det = vmulq_f16(c, vmulq_f16(vld1q_f16(amb_bx_h_.data() + x), v_by));
                            if (surf_lock > 0) {
                                const float16x8_t c_chr = (surf_lock == 1) ? vminq_f16(v_one, vmulq_f16(c_det, v_c135)) : c_det;
                                const float16x8_t ey = vfmaq_f16(vfmaq_f16(vmulq_f16(eb, v_025), eg, v_050), er, v_025);
                                eb = vfmaq_f16(ey, vsubq_f16(eb, ey), c_chr);
                                eg = vfmaq_f16(ey, vsubq_f16(eg, ey), c_chr);
                                er = vfmaq_f16(ey, vsubq_f16(er, ey), c_chr);
                            }
                            const float16x8_t ar = vfmaq_f16(vmulq_f16(vld1q_f16(ar0 + x), v_afy0), vld1q_f16(ar1 + x), v_afy);
                            const float16x8_t ag = vfmaq_f16(vmulq_f16(vld1q_f16(ag0 + x), v_afy0), vld1q_f16(ag1 + x), v_afy);
                            const float16x8_t ab = vfmaq_f16(vmulq_f16(vld1q_f16(ab0 + x), v_afy0), vld1q_f16(ab1 + x), v_afy);
                            const float16x8_t aw = vmulq_f16(v_async_amb, vsubq_f16(v_one, c_det));
                            dpr = vfmaq_f16(vmulq_f16(er, c_det), ar, aw);
                            dpg = vfmaq_f16(vmulq_f16(eg, c_det), ag, aw);
                            dpb = vfmaq_f16(vmulq_f16(eb, c_det), ab, aw);
                        } else {
                            if (surf_lock > 0) {
                                const float16x8_t c_chr = cont_floor
                                    ? ((surf_lock >= 2) ? vfmaq_f16(v_c20, c, v_c80)
                                                        : vminq_f16(v_one, vfmaq_f16(v_c30, c, v_c105)))
                                    : ((surf_lock == 1) ? vminq_f16(v_one, vmulq_f16(c, v_c135)) : c);
                                const float16x8_t ey = vfmaq_f16(vfmaq_f16(vmulq_f16(eb, v_025), eg, v_050), er, v_025);
                                eb = vfmaq_f16(ey, vsubq_f16(eb, ey), c_chr);
                                eg = vfmaq_f16(ey, vsubq_f16(eg, ey), c_chr);
                                er = vfmaq_f16(ey, vsubq_f16(er, ey), c_chr);
                            }
                            const float16x8_t c_eff = cont_floor ? vfmaq_f16(v_amb, c, v_1mamb) : c;
                            dpr = vmulq_f16(er, c_eff);
                            dpg = vmulq_f16(eg, c_eff);
                            dpb = vmulq_f16(eb, c_eff);
                        }
                        float16x8_t out_r, out_g, out_b;
                        hexen_hdr::apply_edit_scrgb_f16(px.val[0], px.val[1], px.val[2],
                                                        pr01, pg01, pb01, dpr, dpg, dpb,
                                                        v_ws, v_iws, out_r, out_g, out_b);
                        px.val[0] = out_r; px.val[1] = out_g; px.val[2] = out_b; px.val[3] = v_one;
                        vst4q_f16(dpf + x * 4, px);
                    }
#endif
                    const float fy = yfr_p[y], fy0 = 1.0f - fy;
                    for (; x < x_enh_end; ++x) {
                        const int o = x * 4;
                        const float Lr = float(spf[o + 0]), Lg = float(spf[o + 1]), Lb = float(spf[o + 2]);
                        const float pr01 = hexen_hdr::scrgb_to_perceptual_01(Lr, iws);
                        const float pg01 = hexen_hdr::scrgb_to_perceptual_01(Lg, iws);
                        const float pb01 = hexen_hdr::scrgb_to_perceptual_01(Lb, iws);
                        const float sr = pr01 * 255.0f, sg = pg01 * 255.0f, sb = pb01 * 255.0f;
                        const float pr = float(pr0[x]) * fy0 + float(pr1[x]) * fy;
                        const float pg = float(pg0[x]) * fy0 + float(pg1[x]) * fy;
                        const float pb = float(pb0[x]) * fy0 + float(pb1[x]) * fy;
                        const float d = std::max(0.0f, std::fabs(sb - pb) + std::fabs(sg - pg) + std::fabs(sr - pr) - dead_f);
                        const float c = 1.0f / (1.0f + d * d * k_f);
                        float er = float(er0[x]) * fy0 + float(er1[x]) * fy;
                        float eg = float(eg0[x]) * fy0 + float(eg1[x]) * fy;
                        float eb = float(eb0[x]) * fy0 + float(eb1[x]) * fy;
                        float dpr_s, dpg_s, dpb_s;
                        if (async_two_band) {
                            const float c_det = c * amb_bx_[size_t(x)] * by_f;
                            if (surf_lock > 0) {
                                const float c_chr = (surf_lock == 1) ? std::min(1.0f, c_det * 1.35f) : c_det;
                                const float ey = 0.25f * eb + 0.50f * eg + 0.25f * er;
                                eb = ey + (eb - ey) * c_chr;
                                eg = ey + (eg - ey) * c_chr;
                                er = ey + (er - ey) * c_chr;
                            }
                            const float ar = float(ar0[x]) * afy0 + float(ar1[x]) * afy;
                            const float ag = float(ag0[x]) * afy0 + float(ag1[x]) * afy;
                            const float ab = float(ab0[x]) * afy0 + float(ab1[x]) * afy;
                            const float aw = async_amb_k * (1.0f - c_det);
                            dpr_s = er * c_det + ar * aw;
                            dpg_s = eg * c_det + ag * aw;
                            dpb_s = eb * c_det + ab * aw;
                        } else {
                            if (surf_lock > 0) {
                                const float c_chr = cont_floor
                                    ? ((surf_lock >= 2) ? (0.20f + 0.80f * c) : std::min(1.0f, 0.30f + 1.05f * c))
                                    : ((surf_lock == 1) ? std::min(1.0f, c * 1.35f) : c);
                                const float ey = 0.25f * eb + 0.50f * eg + 0.25f * er;
                                eb = ey + (eb - ey) * c_chr;
                                eg = ey + (eg - ey) * c_chr;
                                er = ey + (er - ey) * c_chr;
                            }
                            const float c_eff = cont_floor ? (k_amb_f + (1.0f - k_amb_f) * c) : c;
                            dpr_s = er * c_eff;
                            dpg_s = eg * c_eff;
                            dpb_s = eb * c_eff;
                        }
                        float out_r, out_g, out_b;
                        hexen_hdr::apply_edit_scrgb_scalar(Lr, Lg, Lb, pr01, pg01, pb01,
                                                           dpr_s, dpg_s, dpb_s, ws, iws, out_r, out_g, out_b);
                        dpf[o + 0] = (__fp16)out_r;
                        dpf[o + 1] = (__fp16)out_g;
                        dpf[o + 2] = (__fp16)out_b;
                        dpf[o + 3] = (__fp16)1.0f;
                    }
                    if (raw_end > 0) paint_split_line(sp, dp);
                    if (pv_post) post_view->apply_row_rgba16f(y, src_w_, sp, dp, split_x, ws, &hud_proxy_view);
                }
            } else {
                ComposeBandScratch::CornerRow local_cr[2];
                ComposeBandScratch::CornerRow* cr = nullptr;
                if (use_fast_host) {
                    cr = compose_scratches_[size_t(band)].cr;
                    cr[0].gy = -1;
                    cr[1].gy = -1;
                } else {
                    local_cr[0].ensure(pad_w);
                    local_cr[1].ensure(pad_w);
                    cr = local_cr;
                }

                constexpr float kProxyScale = 7.416198487f; // sqrt(55)
                auto fill_crow = [&](int slot, int gy) {
                    cr[slot].gy = gy;
                    const float* prow = motion ? motion->row(proxy_ptr, gy, grid_w_ * 3, true) : proxy_ptr + size_t(gy) * grid_w_ * 3;
                    const float* erow = edit_row(gy, prow);
                    const int max_g = grid_w_ - 1;
                    __fp16* lr = cr[slot].lr.data(); __fp16* lg = cr[slot].lg.data(); __fp16* lb = cr[slot].lb.data();
                    __fp16* hr = cr[slot].hr.data(); __fp16* hg = cr[slot].hg.data(); __fp16* hb = cr[slot].hb.data();
                    __fp16* elr = cr[slot].elr.data(); __fp16* elg = cr[slot].elg.data(); __fp16* elb = cr[slot].elb.data();
                    __fp16* ehr = cr[slot].ehr.data(); __fp16* ehg = cr[slot].ehg.data(); __fp16* ehb = cr[slot].ehb.data();
                    if (use_fast_host) {
                        int x = x_enh_start;
                        for (; x + 8 <= x_enh_end; x += 8) {
                            const auto& group = compose_columns_[x / 8];
                            if (group.offset >= 0) {
                                auto gather = [&](const float* row, float scale,
                                                  __fp16* r0, __fp16* r1, __fp16* g0, __fp16* g1,
                                                  __fp16* b0, __fp16* b1) {
                                    const auto low = vld3q_f32(row + group.offset);
                                    const auto high = group.wide ? vld3q_f32(row + group.offset + 12) : low;
                                    auto expand = [&](int channel, __fp16* l, __fp16* h) {
                                        auto half = [&](float32x4_t v) { return vcvt_f16_f32(vmulq_n_f32(v, scale)); };
                                        const auto a = half(low.val[channel]);
                                        const auto b = group.wide ? half(high.val[channel]) : a;
                                        const auto table = vreinterpretq_u8_f16(vcombine_f16(a, b));
                                        vst1q_f16(l + x, vreinterpretq_f16_u8(vqtbl1q_u8(table, group.lo)));
                                        vst1q_f16(h + x, vreinterpretq_f16_u8(vqtbl1q_u8(table, group.hi)));
                                    };
                                    expand(0, r0, r1);
                                    expand(1, g0, g1);
                                    expand(2, b0, b1);
                                };
                                gather(prow, kProxyScale, lr, hr, lg, hg, lb, hb);
                                gather(erow, edit_gain, elr, ehr, elg, ehg, elb, ehb);
                            } else {
                                for (int i = 0; i < 8; ++i) {
                                    const int xi = x + i;
                                    const int xl = std::clamp(xlo_p[xi] - eff_dx, 0, max_g);
                                    const int xh = std::clamp(xhi_p[xi] - eff_dx, 0, max_g);
                                    lr[xi] = (__fp16)(prow[xl * 3 + 0] * kProxyScale);
                                    lg[xi] = (__fp16)(prow[xl * 3 + 1] * kProxyScale);
                                    lb[xi] = (__fp16)(prow[xl * 3 + 2] * kProxyScale);
                                    hr[xi] = (__fp16)(prow[xh * 3 + 0] * kProxyScale);
                                    hg[xi] = (__fp16)(prow[xh * 3 + 1] * kProxyScale);
                                    hb[xi] = (__fp16)(prow[xh * 3 + 2] * kProxyScale);
                                    elr[xi] = (__fp16)(erow[xl * 3 + 0] * edit_gain);
                                    elg[xi] = (__fp16)(erow[xl * 3 + 1] * edit_gain);
                                    elb[xi] = (__fp16)(erow[xl * 3 + 2] * edit_gain);
                                    ehr[xi] = (__fp16)(erow[xh * 3 + 0] * edit_gain);
                                    ehg[xi] = (__fp16)(erow[xh * 3 + 1] * edit_gain);
                                    ehb[xi] = (__fp16)(erow[xh * 3 + 2] * edit_gain);
                                }
                            }
                        }
                        for (; x < x_enh_end; ++x) {
                            const int xl = std::clamp(xlo_p[x] - eff_dx, 0, max_g);
                            const int xh = std::clamp(xhi_p[x] - eff_dx, 0, max_g);
                            lr[x] = (__fp16)(prow[xl * 3 + 0] * kProxyScale);
                            lg[x] = (__fp16)(prow[xl * 3 + 1] * kProxyScale);
                            lb[x] = (__fp16)(prow[xl * 3 + 2] * kProxyScale);
                            hr[x] = (__fp16)(prow[xh * 3 + 0] * kProxyScale);
                            hg[x] = (__fp16)(prow[xh * 3 + 1] * kProxyScale);
                            hb[x] = (__fp16)(prow[xh * 3 + 2] * kProxyScale);
                            elr[x] = (__fp16)(erow[xl * 3 + 0] * edit_gain);
                            elg[x] = (__fp16)(erow[xl * 3 + 1] * edit_gain);
                            elb[x] = (__fp16)(erow[xl * 3 + 2] * edit_gain);
                            ehr[x] = (__fp16)(erow[xh * 3 + 0] * edit_gain);
                            ehg[x] = (__fp16)(erow[xh * 3 + 1] * edit_gain);
                            ehb[x] = (__fp16)(erow[xh * 3 + 2] * edit_gain);
                        }
                        return;
                    }
                    for (int x = x_enh_start; x < x_enh_end; ++x) {
                        const int xl = std::clamp(xlo_p[x] - eff_dx, 0, max_g);
                        const int xh = std::clamp(xhi_p[x] - eff_dx, 0, max_g);
                        lr[x] = (__fp16)(prow[xl * 3 + 0] * kProxyScale);
                        lg[x] = (__fp16)(prow[xl * 3 + 1] * kProxyScale);
                        lb[x] = (__fp16)(prow[xl * 3 + 2] * kProxyScale);
                        hr[x] = (__fp16)(prow[xh * 3 + 0] * kProxyScale);
                        hg[x] = (__fp16)(prow[xh * 3 + 1] * kProxyScale);
                        hb[x] = (__fp16)(prow[xh * 3 + 2] * kProxyScale);
                        elr[x] = (__fp16)(erow[xl * 3 + 0] * edit_gain);
                        elg[x] = (__fp16)(erow[xl * 3 + 1] * edit_gain);
                        elb[x] = (__fp16)(erow[xl * 3 + 2] * edit_gain);
                        ehr[x] = (__fp16)(erow[xh * 3 + 0] * edit_gain);
                        ehg[x] = (__fp16)(erow[xh * 3 + 1] * edit_gain);
                        ehb[x] = (__fp16)(erow[xh * 3 + 2] * edit_gain);
                    }
                };

                const __fp16* fx_ptr = xfrh_p;
                const __fp16* fx0_ptr = xfr0h_p;
                const float16x8_t v_kproxy = vdupq_n_f16((__fp16)kProxyScale);
                const float16x8_t v_lzero = vdupq_n_f16((__fp16)0.0f);
                const float16x8_t v_lthr = vdupq_n_f16((__fp16)(0.25f * kProxyScale));
                const float16x8_t v_lslp = vdupq_n_f16((__fp16)(0.9f / kProxyScale));
                const float16x8_t v_c35 = vdupq_n_f16((__fp16)3.5f);
                const float16x8_t v_eps = vdupq_n_f16((__fp16)1e-4f);
                const bool cont_floor = anti_flicker_temporal_ && !async_two_band;
                const float k_amb_f = cont_floor ? ((surf_lock >= 2) ? 0.45f : (surf_lock == 1 ? 0.68f : 0.78f)) : 0.0f;
                const float16x8_t v_amb = vdupq_n_f16((__fp16)k_amb_f);
                const float16x8_t v_1mamb = vdupq_n_f16((__fp16)(1.0f - k_amb_f));
                const float16x8_t v_async_amb = vdupq_n_f16((__fp16)async_amb_k);
                const float16x8_t v_c20 = vdupq_n_f16((__fp16)0.20f);
                const float16x8_t v_c80 = vdupq_n_f16((__fp16)0.80f);
                const float16x8_t v_c30 = vdupq_n_f16((__fp16)0.30f);
                const float16x8_t v_c70 = vdupq_n_f16((__fp16)0.70f);

                for (int y = y0; y < y1; ++y) {
                    const int yl = std::clamp(ylo_p[y] - eff_dy, 0, grid_h_ - 1);
                    const int yh = std::clamp(yhi_p[y] - eff_dy, 0, grid_h_ - 1);
                    int s_lo = 0, s_hi = 1;
                    if (yl == yh) {
                        if (cr[0].gy == yl) { s_lo = s_hi = 0; }
                        else if (cr[1].gy == yl) { s_lo = s_hi = 1; }
                        else { fill_crow(0, yl); s_lo = s_hi = 0; }
                    } else {
                        s_lo = (cr[0].gy == yl) ? 0 : (cr[1].gy == yl ? 1 : -1);
                        s_hi = (cr[0].gy == yh) ? 0 : (cr[1].gy == yh ? 1 : -1);
                        if (s_lo < 0) { s_lo = (s_hi == 0) ? 1 : 0; fill_crow(s_lo, yl); }
                        if (s_hi < 0) { s_hi = 1 - s_lo; fill_crow(s_hi, yh); }
                    }
                    int sa_lo = 0, sa_hi = 0;
                    if (async_two_band) fetch_arows(y, sa_lo, sa_hi);
                    const float afy = async_two_band ? amb_yfr_[size_t(y)] : 0.0f;
                    const float afy0 = 1.0f - afy;
                    const float by_f = async_two_band ? amb_by_[size_t(y)] : 1.0f;
                    const float16x8_t v_afy = vdupq_n_f16((__fp16)afy);
                    const float16x8_t v_afy0 = vdupq_n_f16((__fp16)afy0);
                    const float16x8_t v_by = vdupq_n_f16((__fp16)by_f);
                    const __fp16 *ab0 = async_two_band ? (h_ab_ptr + size_t(sa_lo) * pad_w) : nullptr;
                    const __fp16 *ab1 = async_two_band ? (h_ab_ptr + size_t(sa_hi) * pad_w) : nullptr;
                    const __fp16 *ag0 = async_two_band ? (h_ag_ptr + size_t(sa_lo) * pad_w) : nullptr;
                    const __fp16 *ag1 = async_two_band ? (h_ag_ptr + size_t(sa_hi) * pad_w) : nullptr;
                    const __fp16 *ar0 = async_two_band ? (h_ar_ptr + size_t(sa_lo) * pad_w) : nullptr;
                    const __fp16 *ar1 = async_two_band ? (h_ar_ptr + size_t(sa_hi) * pad_w) : nullptr;
                    const ComposeBandScratch::CornerRow& c0 = cr[s_lo];
                    const ComposeBandScratch::CornerRow& c1 = cr[s_hi];
                    const float16x8_t v_fy  = vdupq_n_f16((__fp16)yfr_p[y]);
                    const float16x8_t v_fy0 = vdupq_n_f16((__fp16)(1.0f - yfr_p[y]));
                    const uint8_t* sp = src_f16 + size_t(y) * size_t(src_pitch);
                    uint8_t* dp = dst_f16 + size_t(y) * size_t(dst_pitch);
                    const __fp16* spf = reinterpret_cast<const __fp16*>(sp);
                    __fp16* dpf = reinterpret_cast<__fp16*>(dp);

                    if (raw_end > 0) copy_raw_prefix(sp, dp);

                    int x = x_enh_start;
#if defined(__aarch64__)
                    for (; x + 8 <= x_enh_end; x += 8) {
                        float16x8x4_t px = vld4q_f16(spf + x * 4);
                        const float16x8_t pr01 = hexen_hdr::scrgb_to_perceptual_01_f16(px.val[0], v_iws);
                        const float16x8_t pg01 = hexen_hdr::scrgb_to_perceptual_01_f16(px.val[1], v_iws);
                        const float16x8_t pb01 = hexen_hdr::scrgb_to_perceptual_01_f16(px.val[2], v_iws);
                        const float16x8_t srs = vmulq_f16(pr01, v_kproxy);
                        const float16x8_t sgs = vmulq_f16(pg01, v_kproxy);
                        const float16x8_t sbs = vmulq_f16(pb01, v_kproxy);
                        const float16x8_t pmax_s = vmaxq_f16(vmaxq_f16(sbs, sgs), srs);

                        const float16x8_t v_fx  = vld1q_f16(fx_ptr + x);
                        const float16x8_t v_fx0 = vld1q_f16(fx0_ptr + x);

                        auto range8 = [&](const __fp16* pb, const __fp16* pg, const __fp16* pr) {
                            const float16x8_t vpb = vld1q_f16(pb + x);
                            const float16x8_t vpg = vld1q_f16(pg + x);
                            const float16x8_t vpr = vld1q_f16(pr + x);
                            const float16x8_t db = vsubq_f16(sbs, vpb);
                            const float16x8_t dg = vsubq_f16(sgs, vpg);
                            const float16x8_t dr = vsubq_f16(srs, vpr);
                            const float16x8_t pmax = vmaxq_f16(pmax_s, vmaxq_f16(vmaxq_f16(vpb, vpg), vpr));
                            const float16x8_t lden = vfmaq_f16(v_one, vmaxq_f16(v_lzero, vsubq_f16(pmax, v_lthr)), v_lslp);
                            const float16x8_t lden2 = vmulq_f16(lden, lden);
                            const float16x8_t denom = vfmaq_f16(vfmaq_f16(vfmaq_f16(lden2, db, db), dg, dg), dr, dr);
                            return vmulq_f16(lden2, fast_rcp_f16(denom));
                        };
                        const float16x8_t r00 = range8(c0.lb.data(), c0.lg.data(), c0.lr.data());
                        const float16x8_t r01 = range8(c0.hb.data(), c0.hg.data(), c0.hr.data());
                        const float16x8_t r10 = range8(c1.lb.data(), c1.lg.data(), c1.lr.data());
                        const float16x8_t r11 = range8(c1.hb.data(), c1.hg.data(), c1.hr.data());
                        const float16x8_t w00 = vmulq_f16(vmulq_f16(v_fy0, v_fx0), r00);
                        const float16x8_t w01 = vmulq_f16(vmulq_f16(v_fy0, v_fx),  r01);
                        const float16x8_t w10 = vmulq_f16(vmulq_f16(v_fy,  v_fx0), r10);
                        const float16x8_t w11 = vmulq_f16(vmulq_f16(v_fy,  v_fx),  r11);

                        const float16x8_t wsum = vaddq_f16(vaddq_f16(w00, w01), vaddq_f16(w10, w11));
                        float16x8_t conf = vminq_f16(v_one, vmulq_f16(wsum, v_c35));
                        auto accum8 = [&](const __fp16* e0l, const __fp16* e0h,
                                          const __fp16* e1l, const __fp16* e1h) {
                            float16x8_t acc = vmulq_f16(vld1q_f16(e0l + x), w00);
                            acc = vfmaq_f16(acc, vld1q_f16(e0h + x), w01);
                            acc = vfmaq_f16(acc, vld1q_f16(e1l + x), w10);
                            return vfmaq_f16(acc, vld1q_f16(e1h + x), w11);
                        };
                        float16x8_t dpr, dpg, dpb;
                        if (async_two_band) {
                            if (surf_lock > 0) {
                                const float16x8_t r_best = vmaxq_f16(vmaxq_f16(r00, r01), vmaxq_f16(r10, r11));
                                const float16x8_t r_att  = (surf_lock >= 2) ? vmulq_f16(r_best, r_best) : r_best;
                                conf = vmulq_f16(conf, r_att);
                            }
                            const float16x8_t c_det = vmulq_f16(conf, vmulq_f16(vld1q_f16(amb_bx_h_.data() + x), v_by));
                            const float16x8_t norm = fast_rcp_f16(vaddq_f16(wsum, v_eps));
                            float16x8_t er = vmulq_f16(accum8(c0.elr.data(), c0.ehr.data(), c1.elr.data(), c1.ehr.data()), norm);
                            float16x8_t eg = vmulq_f16(accum8(c0.elg.data(), c0.ehg.data(), c1.elg.data(), c1.ehg.data()), norm);
                            float16x8_t eb = vmulq_f16(accum8(c0.elb.data(), c0.ehb.data(), c1.elb.data(), c1.ehb.data()), norm);
                            if (surf_lock > 0) {
                                const float16x8_t ey = vfmaq_f16(vfmaq_f16(vmulq_f16(eb, v_025), eg, v_050), er, v_025);
                                er = vfmaq_f16(ey, vsubq_f16(er, ey), c_det);
                                eg = vfmaq_f16(ey, vsubq_f16(eg, ey), c_det);
                                eb = vfmaq_f16(ey, vsubq_f16(eb, ey), c_det);
                            }
                            const float16x8_t ar = vfmaq_f16(vmulq_f16(vld1q_f16(ar0 + x), v_afy0), vld1q_f16(ar1 + x), v_afy);
                            const float16x8_t ag = vfmaq_f16(vmulq_f16(vld1q_f16(ag0 + x), v_afy0), vld1q_f16(ag1 + x), v_afy);
                            const float16x8_t ab = vfmaq_f16(vmulq_f16(vld1q_f16(ab0 + x), v_afy0), vld1q_f16(ab1 + x), v_afy);
                            const float16x8_t aw = vmulq_f16(v_async_amb, vsubq_f16(v_one, c_det));
                            dpr = vfmaq_f16(vmulq_f16(er, c_det), ar, aw);
                            dpg = vfmaq_f16(vmulq_f16(eg, c_det), ag, aw);
                            dpb = vfmaq_f16(vmulq_f16(eb, c_det), ab, aw);
                        } else if (surf_lock > 0) {
                            const float16x8_t r_best = vmaxq_f16(vmaxq_f16(r00, r01), vmaxq_f16(r10, r11));
                            const float16x8_t r_att  = (surf_lock >= 2) ? vmulq_f16(r_best, r_best) : r_best;
                            conf = vmulq_f16(conf, r_att);
                            const float16x8_t norm = fast_rcp_f16(vaddq_f16(wsum, v_eps));
                            float16x8_t er = vmulq_f16(accum8(c0.elr.data(), c0.ehr.data(), c1.elr.data(), c1.ehr.data()), norm);
                            float16x8_t eg = vmulq_f16(accum8(c0.elg.data(), c0.ehg.data(), c1.elg.data(), c1.ehg.data()), norm);
                            float16x8_t eb = vmulq_f16(accum8(c0.elb.data(), c0.ehb.data(), c1.elb.data(), c1.ehb.data()), norm);
                            const float16x8_t ey = vfmaq_f16(vfmaq_f16(vmulq_f16(eb, v_025), eg, v_050), er, v_025);
                            const float16x8_t c_chr = cont_floor
                                ? ((surf_lock >= 2) ? vfmaq_f16(v_c20, conf, v_c80) : vfmaq_f16(v_c30, conf, v_c70))
                                : conf;
                            const float16x8_t c_eff = cont_floor ? vfmaq_f16(v_amb, conf, v_1mamb) : conf;
                            er = vfmaq_f16(ey, vsubq_f16(er, ey), c_chr);
                            eg = vfmaq_f16(ey, vsubq_f16(eg, ey), c_chr);
                            eb = vfmaq_f16(ey, vsubq_f16(eb, ey), c_chr);
                            dpr = vmulq_f16(er, c_eff);
                            dpg = vmulq_f16(eg, c_eff);
                            dpb = vmulq_f16(eb, c_eff);
                        } else {
                            const float16x8_t c_eff = cont_floor ? vfmaq_f16(v_amb, conf, v_1mamb) : conf;
                            const float16x8_t invw = vmulq_f16(c_eff, fast_rcp_f16(vaddq_f16(wsum, v_eps)));
                            dpr = vmulq_f16(accum8(c0.elr.data(), c0.ehr.data(), c1.elr.data(), c1.ehr.data()), invw);
                            dpg = vmulq_f16(accum8(c0.elg.data(), c0.ehg.data(), c1.elg.data(), c1.ehg.data()), invw);
                            dpb = vmulq_f16(accum8(c0.elb.data(), c0.ehb.data(), c1.elb.data(), c1.ehb.data()), invw);
                        }
                        float16x8_t out_r, out_g, out_b;
                        hexen_hdr::apply_edit_scrgb_f16(px.val[0], px.val[1], px.val[2],
                                                        pr01, pg01, pb01, dpr, dpg, dpb,
                                                        v_ws, v_iws, out_r, out_g, out_b);
                        px.val[0] = out_r; px.val[1] = out_g; px.val[2] = out_b; px.val[3] = v_one;
                        vst4q_f16(dpf + x * 4, px);
                    }
#endif
                    const float fy = yfr_p[y], fy0 = 1.0f - fy;
                    for (; x < x_enh_end; ++x) {
                        const int o = x * 4;
                        const float Lr = float(spf[o + 0]), Lg = float(spf[o + 1]), Lb = float(spf[o + 2]);
                        const float pr01 = hexen_hdr::scrgb_to_perceptual_01(Lr, iws);
                        const float pg01 = hexen_hdr::scrgb_to_perceptual_01(Lg, iws);
                        const float pb01 = hexen_hdr::scrgb_to_perceptual_01(Lb, iws);
                        const float srs = pr01 * kProxyScale, sgs = pg01 * kProxyScale, sbs = pb01 * kProxyScale;
                        const float pmax_s = std::max(sbs, std::max(sgs, srs));
                        const float fx = xfr_p[x], fx0 = 1.0f - fx;
                        auto rf = [&](float pb, float pg, float pr) {
                            const float db = sbs - pb, dg = sgs - pg, dr = srs - pr;
                            const float pmax = std::max(pmax_s, std::max(pb, std::max(pg, pr)));
                            const float lden = 1.0f + (0.9f / kProxyScale) * std::max(0.0f, pmax - 0.25f * kProxyScale);
                            const float lden2 = lden * lden;
                            return lden2 / (lden2 + db * db + dg * dg + dr * dr);
                        };
                        const float r00 = rf(float(c0.lb[x]), float(c0.lg[x]), float(c0.lr[x]));
                        const float r01 = rf(float(c0.hb[x]), float(c0.hg[x]), float(c0.hr[x]));
                        const float r10 = rf(float(c1.lb[x]), float(c1.lg[x]), float(c1.lr[x]));
                        const float r11 = rf(float(c1.hb[x]), float(c1.hg[x]), float(c1.hr[x]));
                        const float w00 = fy0 * fx0 * r00;
                        const float w01 = fy0 * fx  * r01;
                        const float w10 = fy  * fx0 * r10;
                        const float w11 = fy  * fx  * r11;
                        const float wsum = w00 + w01 + w10 + w11;
                        float conf = std::min(1.0f, wsum * 3.5f);
                        const float norm = 1.0f / (wsum + 1e-6f);
                        float er = (float(c0.elr[x])*w00 + float(c0.ehr[x])*w01 + float(c1.elr[x])*w10 + float(c1.ehr[x])*w11) * norm;
                        float eg = (float(c0.elg[x])*w00 + float(c0.ehg[x])*w01 + float(c1.elg[x])*w10 + float(c1.ehg[x])*w11) * norm;
                        float eb = (float(c0.elb[x])*w00 + float(c0.ehb[x])*w01 + float(c1.elb[x])*w10 + float(c1.ehb[x])*w11) * norm;
                        float dpr_s, dpg_s, dpb_s;
                        if (async_two_band) {
                            if (surf_lock > 0) {
                                const float r_best = std::max({r00, r01, r10, r11});
                                conf *= (surf_lock >= 2) ? (r_best * r_best) : r_best;
                            }
                            const float c_det = conf * amb_bx_[size_t(x)] * by_f;
                            if (surf_lock > 0) {
                                const float ey = 0.25f * eb + 0.50f * eg + 0.25f * er;
                                er = ey + (er - ey) * c_det;
                                eg = ey + (eg - ey) * c_det;
                                eb = ey + (eb - ey) * c_det;
                            }
                            const float ar = float(ar0[x]) * afy0 + float(ar1[x]) * afy;
                            const float ag = float(ag0[x]) * afy0 + float(ag1[x]) * afy;
                            const float ab = float(ab0[x]) * afy0 + float(ab1[x]) * afy;
                            const float aw = async_amb_k * (1.0f - c_det);
                            dpr_s = er * c_det + ar * aw;
                            dpg_s = eg * c_det + ag * aw;
                            dpb_s = eb * c_det + ab * aw;
                        } else {
                            if (surf_lock > 0) {
                                const float r_best = std::max({r00, r01, r10, r11});
                                conf *= (surf_lock >= 2) ? (r_best * r_best) : r_best;
                                const float c_chr = cont_floor
                                    ? ((surf_lock >= 2) ? (0.20f + 0.80f * conf) : (0.30f + 0.70f * conf))
                                    : conf;
                                const float ey = 0.25f * eb + 0.50f * eg + 0.25f * er;
                                er = ey + (er - ey) * c_chr;
                                eg = ey + (eg - ey) * c_chr;
                                eb = ey + (eb - ey) * c_chr;
                            }
                            const float c_eff = cont_floor ? (k_amb_f + (1.0f - k_amb_f) * conf) : conf;
                            dpr_s = er * c_eff;
                            dpg_s = eg * c_eff;
                            dpb_s = eb * c_eff;
                        }
                        float out_r, out_g, out_b;
                        hexen_hdr::apply_edit_scrgb_scalar(Lr, Lg, Lb, pr01, pg01, pb01,
                                                           dpr_s, dpg_s, dpb_s, ws, iws, out_r, out_g, out_b);
                        dpf[o + 0] = (__fp16)out_r;
                        dpf[o + 1] = (__fp16)out_g;
                        dpf[o + 2] = (__fp16)out_b;
                        dpf[o + 3] = (__fp16)1.0f;
                    }
                    if (raw_end > 0) paint_split_line(sp, dp);
                    if (pv_post) post_view->apply_row_rgba16f(y, src_w_, sp, dp, split_x, ws, &hud_proxy_view);
                }
            }
#if defined(__aarch64__)
            __builtin_arm_dmb(15);
#endif
        });
    }

private:
    // Quantize the signed correction before adding the integer source.
    // Rounding source + delta in FP16 first biases bright pixels towards
    // even byte values. Keep half-way ties symmetric in delta space.
    static inline uint8x8_t add_edit_u8(uint8x8_t src, float16x8_t edit, float16x8_t weight) {
        const auto delta = vcvtnq_s16_f16(vmulq_f16(edit, weight));
        return vqmovun_s16(vqaddq_s16(vreinterpretq_s16_u16(vmovl_u8(src)), delta));
    }

    static inline float16x8_t fast_rcp_f16(float16x8_t d) {
        float16x8_t e = vrecpeq_f16(d);
        return vmulq_f16(e, vrecpsq_f16(d, e));
    }

    static inline float32x4_t fast_rcp_f32(float32x4_t d) {
        float32x4_t e = vrecpeq_f32(d);
        return vmulq_f32(e, vrecpsq_f32(d, e));
    }

    // Legacy r29 White Point rules (kept behind --legacy-bright for direct A/B comparison).
    template<bool HiWp>
    static inline float32x4_t wp_cand_ch_f32(float32x4_t pa, float32x4_t pb, float32x4_t h025,
                                               float32x4_t v_wp, float32x4_t v_inv_wp,
                                               float32x4_t& d_scene_out) {
        const float32x4_t v_zero = vdupq_n_f32(0.0f);
        const float32x4_t v_one = vdupq_n_f32(1.0f);
        const float32x4_t pn = vminq_f32(vmaxq_f32(vmulq_f32(pa, v_inv_wp), v_zero), v_one);
        const float32x4_t xn = vminq_f32(vmaxq_f32(vaddq_f32(pn, h025), v_zero), v_one);
        const float32x4_t d_scaled = vmulq_f32(vsubq_f32(xn, pn), v_wp);
        if constexpr (HiWp) {
            const float32x4_t hi_t = vminq_f32(vmaxq_f32(vmulq_n_f32(vsubq_f32(pb, vdupq_n_f32(0.25f)), 2.0f), v_zero), v_one);
            const float32x4_t d_scene = vfmsq_f32(d_scaled, vmaxq_f32(v_zero, d_scaled), hi_t);
            float32x4_t cand = vaddq_f32(pa, d_scene);
            cand = vfmsq_f32(cand, vmaxq_f32(v_zero, vsubq_f32(cand, pb)), hi_t);
            d_scene_out = d_scene;
            return cand;
        } else {
            d_scene_out = d_scaled;
            return vaddq_f32(pa, d_scaled);
        }
    }

    template<bool HiWp>
    static inline float32x4_t wp_shoulder_ch_f32(float32x4_t pa, float32x4_t pb,
                                                   float32x4_t cand, float32x4_t d_scene) {
        const float32x4_t v_zero = vdupq_n_f32(0.0f);
        const float32x4_t v_one = vdupq_n_f32(1.0f);
        const float32x4_t v_eps = vdupq_n_f32(1e-6f);
        const float32x4_t v_knee = vdupq_n_f32(HiWp ? 0.75f : 0.85f);
        const float32x4_t v_ceil = vdupq_n_f32(HiWp ? 0.96f : 1.0f);
        const float32x4_t base_k = vmaxq_f32(HiWp ? pb : pa, v_knee);
        const float32x4_t hr = vmaxq_f32(v_zero, vsubq_f32(v_ceil, base_k));
        const float32x4_t ex = vmaxq_f32(v_zero, vsubq_f32(cand, base_k));
        const float32x4_t soft = vaddq_f32(base_k, vmulq_f32(vmulq_f32(hr, ex), fast_rcp_f32(vaddq_f32(vaddq_f32(hr, ex), v_eps))));
        const uint32x4_t pos_cond = HiWp ? vcgtq_f32(cand, pb) : vcgtq_f32(d_scene, v_zero);
        const uint32x4_t use_soft = vandq_u32(pos_cond, vcgtq_f32(cand, v_knee));
        const float32x4_t clamped = vminq_f32(vmaxq_f32(cand, v_zero), v_one);
        return vsubq_f32(vbslq_f32(use_soft, soft, clamped), pb);
    }

public:
    template<bool HiWp>
    static inline void white_point_edit_legacy_rgb3_f32(float32x4x3_t pa, float32x4x3_t pb,
                                                        float32x4_t h0, float32x4_t h1, float32x4_t h2,
                                                        float32x4_t v_wp, float32x4_t v_inv_wp,
                                                        float32x4_t& er, float32x4_t& eg, float32x4_t& eb) {
        float32x4_t ds0, ds1, ds2;
        const float32x4_t c0 = wp_cand_ch_f32<HiWp>(pa.val[0], pb.val[0], h0, v_wp, v_inv_wp, ds0);
        const float32x4_t c1 = wp_cand_ch_f32<HiWp>(pa.val[1], pb.val[1], h1, v_wp, v_inv_wp, ds1);
        const float32x4_t c2 = wp_cand_ch_f32<HiWp>(pa.val[2], pb.val[2], h2, v_wp, v_inv_wp, ds2);
        const float32x4_t vmax_c = vmaxq_f32(vmaxq_f32(c0, c1), c2);
        if (vmaxvq_f32(vmax_c) <= (HiWp ? 0.75f : 0.85f)) {
            const float32x4_t v_zero = vdupq_n_f32(0.0f);
            const float32x4_t v_one = vdupq_n_f32(1.0f);
            er = vsubq_f32(vminq_f32(vmaxq_f32(c0, v_zero), v_one), pb.val[0]);
            eg = vsubq_f32(vminq_f32(vmaxq_f32(c1, v_zero), v_one), pb.val[1]);
            eb = vsubq_f32(vminq_f32(vmaxq_f32(c2, v_zero), v_one), pb.val[2]);
            return;
        }
        er = wp_shoulder_ch_f32<HiWp>(pa.val[0], pb.val[0], c0, ds0);
        eg = wp_shoulder_ch_f32<HiWp>(pa.val[1], pb.val[1], c1, ds1);
        eb = wp_shoulder_ch_f32<HiWp>(pa.val[2], pb.val[2], c2, ds2);
    }

    static inline float white_point_edit_legacy_scalar(float pa, float pb, float h025, float wp, float inv_wp) {
        const bool hi_wp = (wp > 1.001f);
        const float knee = hi_wp ? 0.75f : 0.85f;
        const float ceil_v = hi_wp ? 0.96f : 1.0f;
        const float pn = std::clamp(pa * inv_wp, 0.0f, 1.0f);
        const float xn = std::clamp(pn + h025, 0.0f, 1.0f);
        const float d_raw = xn - pn;
        float eff_gain = wp;
        float hi_t = 0.0f;
        if (hi_wp) {
            hi_t = std::clamp((pb - 0.25f) * 2.0f, 0.0f, 1.0f);
            if (d_raw > 0.0f) eff_gain = wp * (1.0f - hi_t);
        }
        const float d_scene = d_raw * eff_gain;
        float cand = pa + d_scene;
        if (hi_wp && cand > pb) {
            cand = pb + (cand - pb) * (1.0f - hi_t);
        }
        float out;
        if ((hi_wp ? (cand > pb) : (d_scene > 0.0f)) && cand > knee) {
            const float base_k = std::max(hi_wp ? pb : pa, knee);
            const float hr = std::max(0.0f, ceil_v - base_k);
            const float ex = std::max(0.0f, cand - base_k);
            out = base_k + (hr * ex) / (hr + ex + 1e-6f);
        } else {
            out = std::clamp(cand, 0.0f, 1.0f);
        }
        return out - pb;
    }

    // Unified continuous boost-aware White Point rule (Step 2): single continuous formula for every W.
    // Darkening keeps exact inverse exposure scaling W*dh (preserving shadow depth & highlight recovery),
    // while brightening caps display scale at min(W, 1.0), clamps c <= 1.0 before Boost, and rolls smoothly
    // above knee (0.80) toward 254/255 — restoring bright lighting without SDR daylight blowout, W>1 raw
    // flicker amplification, or extra clipping.
    static inline void white_point_edit_rgb3_f32(float32x4x3_t pa, float32x4x3_t pb,
                                                 float32x4_t h0, float32x4_t h1, float32x4_t h2,
                                                 float32x4_t v_wp, float32x4_t v_inv_wp,
                                                 float32x4_t v_g, float32x4_t v_inv_g, float32x4_t v_knee,
                                                 float32x4_t& er, float32x4_t& eg, float32x4_t& eb) {
        const float32x4_t v_zero = vdupq_n_f32(0.0f);
        const float32x4_t v_one = vdupq_n_f32(1.0f);
        const float32x4_t v_ceil = vdupq_n_f32(254.0f / 255.0f);
        const float32x4_t v_sc_pos = vminq_f32(v_wp, v_one);
        auto calc_c = [&](float32x4_t a, float32x4_t h) {
            const float32x4_t n = vminq_f32(vmaxq_f32(vmulq_f32(a, v_inv_wp), v_zero), v_one);
            const float32x4_t nh = vminq_f32(vmaxq_f32(vaddq_f32(n, h), v_zero), v_one);
            const float32x4_t dh = vsubq_f32(nh, n);
            const float32x4_t sc = vbslq_f32(vcgtq_f32(dh, v_zero), v_sc_pos, v_wp);
            return vminq_f32(vfmaq_f32(a, dh, sc), v_one);
        };
        const float32x4_t c0 = calc_c(pa.val[0], h0);
        const float32x4_t c1 = calc_c(pa.val[1], h1);
        const float32x4_t c2 = calc_c(pa.val[2], h2);
        const float32x4_t d0 = vsubq_f32(c0, pb.val[0]);
        const float32x4_t d1 = vsubq_f32(c1, pb.val[1]);
        const float32x4_t d2 = vsubq_f32(c2, pb.val[2]);
        const float32x4_t t0 = vfmaq_f32(pb.val[0], d0, v_g);
        const float32x4_t t1 = vfmaq_f32(pb.val[1], d1, v_g);
        const float32x4_t t2 = vfmaq_f32(pb.val[2], d2, v_g);
        const float32x4_t vmax_t = vmaxq_f32(vmaxq_f32(t0, t1), t2);
        const float32x4_t vmin_c = vminq_f32(vminq_f32(c0, c1), c2);
        if (vmaxvq_f32(vmax_t) <= vgetq_lane_f32(v_knee, 0) && vminvq_f32(vmin_c) >= 0.0f) {
            er = d0;
            eg = d1;
            eb = d2;
            return;
        }
        const float32x4_t v_eps = vdupq_n_f32(1e-6f);
        auto finish = [&](float32x4_t c, float32x4_t b, float32x4_t d, float32x4_t t) {
            const float32x4_t k = vmaxq_f32(b, v_knee);
            const float32x4_t r = vmaxq_f32(v_zero, vsubq_f32(v_ceil, k));
            const float32x4_t x = vmaxq_f32(v_zero, vsubq_f32(t, k));
            const float32x4_t t_soft = vfmaq_f32(k, vmulq_f32(r, x), fast_rcp_f32(vaddq_f32(vaddq_f32(r, x), v_eps)));
            const float32x4_t e_soft = vmulq_f32(vsubq_f32(t_soft, b), v_inv_g);
            const float32x4_t e_pos = vbslq_f32(vcgtq_f32(t, v_knee), e_soft, d);
            const float32x4_t e_neg = vsubq_f32(vmaxq_f32(c, v_zero), b);
            return vbslq_f32(vcgtq_f32(c, b), e_pos, e_neg);
        };
        er = finish(c0, pb.val[0], d0, t0);
        eg = finish(c1, pb.val[1], d1, t1);
        eb = finish(c2, pb.val[2], d2, t2);
    }

    static inline float32x4_t white_point_edit_f32(float32x4_t pa, float32x4_t pb, float32x4_t h025,
                                                   float32x4_t v_wp, float32x4_t v_inv_wp,
                                                   float32x4_t v_g = vdupq_n_f32(1.0f),
                                                   float32x4_t v_inv_g = vdupq_n_f32(1.0f),
                                                   float32x4_t v_knee = vdupq_n_f32(0.80f)) {
        const float32x4_t v_zero = vdupq_n_f32(0.0f);
        const float32x4_t v_one = vdupq_n_f32(1.0f);
        const float32x4_t v_ceil = vdupq_n_f32(254.0f / 255.0f);
        const float32x4_t v_sc_pos = vminq_f32(v_wp, v_one);
        const float32x4_t v_eps = vdupq_n_f32(1e-6f);
        const float32x4_t n = vminq_f32(vmaxq_f32(vmulq_f32(pa, v_inv_wp), v_zero), v_one);
        const float32x4_t nh = vminq_f32(vmaxq_f32(vaddq_f32(n, h025), v_zero), v_one);
        const float32x4_t dh = vsubq_f32(nh, n);
        const float32x4_t sc = vbslq_f32(vcgtq_f32(dh, v_zero), v_sc_pos, v_wp);
        const float32x4_t c = vminq_f32(vfmaq_f32(pa, dh, sc), v_one);
        const float32x4_t d = vsubq_f32(c, pb);
        const float32x4_t t = vfmaq_f32(pb, d, v_g);
        const float32x4_t k = vmaxq_f32(pb, v_knee);
        const float32x4_t r = vmaxq_f32(v_zero, vsubq_f32(v_ceil, k));
        const float32x4_t x = vmaxq_f32(v_zero, vsubq_f32(t, k));
        const float32x4_t t_soft = vfmaq_f32(k, vmulq_f32(r, x), fast_rcp_f32(vaddq_f32(vaddq_f32(r, x), v_eps)));
        const float32x4_t e_soft = vmulq_f32(vsubq_f32(t_soft, pb), v_inv_g);
        const float32x4_t e_pos = vbslq_f32(vcgtq_f32(t, v_knee), e_soft, d);
        const float32x4_t e_neg = vsubq_f32(vmaxq_f32(c, v_zero), pb);
        return vbslq_f32(vcgtq_f32(c, pb), e_pos, e_neg);
    }

    static inline float white_point_edit_scalar(float pa, float pb, float h025, float wp, float inv_wp,
                                                float boost_g = 1.0f, float knee = 0.80f) {
        const float g = std::max(1.0f, boost_g);
        const float n = std::clamp(pa * inv_wp, 0.0f, 1.0f);
        const float dh = std::clamp(n + h025, 0.0f, 1.0f) - n;
        const float sc = (dh > 0.0f) ? std::min(wp, 1.0f) : wp;
        const float c = std::min(pa + sc * dh, 1.0f);
        if (c <= pb) {
            return std::max(c, 0.0f) - pb;
        }
        float t = pb + g * (c - pb);
        if (t > knee) {
            constexpr float kCeil = 254.0f / 255.0f;
            const float k = std::max(pb, knee);
            const float r = std::max(0.0f, kCeil - k);
            const float x = t - k;
            t = k + (r * x) / (r + x + 1e-6f);
            return (t - pb) / g;
        }
        return c - pb;
    }

private:
    static inline float32x4_t fast_sigmoid_f32(float32x4_t x) {
        x = vminq_f32(vmaxq_f32(x, vdupq_n_f32(-16.0f)), vdupq_n_f32(16.0f));
        float32x4_t z = vrndnq_f32(vmulq_f32(x, vdupq_n_f32(-1.44269504089f)));
        float32x4_t nx = vnegq_f32(x);
        float32x4_t r = vfmsq_f32(vfmsq_f32(nx, z, vdupq_n_f32(0.69314575195f)), z, vdupq_n_f32(1.42860676533e-6f));
        float32x4_t p = vdupq_n_f32(0.041666667f);
        p = vfmaq_f32(vdupq_n_f32(0.16666667f), p, r);
        p = vfmaq_f32(vdupq_n_f32(0.5f), p, r);
        p = vfmaq_f32(vdupq_n_f32(1.0f), p, r);
        p = vfmaq_f32(vdupq_n_f32(1.0f), p, r);
        int32x4_t pow2 = vshlq_n_s32(vaddq_s32(vcvtq_s32_f32(z), vdupq_n_s32(127)), 23);
        float32x4_t ex = vmulq_f32(p, vreinterpretq_f32_s32(pow2));
        return fast_rcp_f32(vaddq_f32(vdupq_n_f32(1.0f), ex));
    }

    // Shared 8-pixel NEON U16 head decoder + static-pixel temporal gate (used for both 1x & 2x passes)
    void apply_anti_flicker_temporal_neon(const float* cur_proxy,
                                          const float* prev_proxy,
                                          const float* prev_edit,
                                          float* dst_edit,
                                          float dx_f,
                                          float dy_f,
                                          float max_alpha,
                                          returnal_fast::ThreadPool& pool,
                                          __fp16* dst_fp16_rgba = nullptr) const {
        // 1. Input-change-gated global edit-DC damping (~10 us): kills whole-frame
        //    Preset B U8 exposure chatter while releasing cleanly on genuine exposure shifts.
        const int my = std::max(1, grid_h_ / 12);
        const int mx = std::max(1, grid_w_ / 12);
        const int step_y = std::max(1, (grid_h_ - 2 * my) / 48);
        const int step_x = std::max(1, (grid_w_ - 2 * mx) / 64);
        double cur_p_sum[3]{}, prev_p_sum[3]{}, cur_e_sum[3]{}, prev_e_sum[3]{};
        uint64_t dc_cnt = 0;
        for (int y = my; y < grid_h_ - my; y += step_y) {
            const size_t row_off = size_t(y) * size_t(grid_w_) * 3;
            const float* cp = cur_proxy + row_off;
            const float* pp = prev_proxy + row_off;
            const float* ce = dst_edit + row_off;
            const float* pe = prev_edit + row_off;
            for (int x = mx; x < grid_w_ - mx; x += step_x) {
                const int k = x * 3;
                cur_p_sum[0] += cp[k + 0]; cur_p_sum[1] += cp[k + 1]; cur_p_sum[2] += cp[k + 2];
                prev_p_sum[0] += pp[k + 0]; prev_p_sum[1] += pp[k + 1]; prev_p_sum[2] += pp[k + 2];
                cur_e_sum[0] += ce[k + 0]; cur_e_sum[1] += ce[k + 1]; cur_e_sum[2] += ce[k + 2];
                prev_e_sum[0] += pe[k + 0]; prev_e_sum[1] += pe[k + 1]; prev_e_sum[2] += pe[k + 2];
                ++dc_cnt;
            }
        }
        float dc_corr[3]{0.0f, 0.0f, 0.0f};
        if (dc_cnt > 0) {
            const float inv_n = 1.0f / float(dc_cnt);
            const float src_dc =
                std::fabs(float(cur_p_sum[0] - prev_p_sum[0]) * inv_n) +
                std::fabs(float(cur_p_sum[1] - prev_p_sum[1]) * inv_n) +
                std::fabs(float(cur_p_sum[2] - prev_p_sum[2]) * inv_n);
            const float dc_gate = std::clamp(1.0f - std::max(0.0f, src_dc - 0.004f) * 28.0f, 0.0f, 1.0f);
            const float a_dc = 0.85f * dc_gate;
            for (int c = 0; c < 3; ++c) {
                const float delta_m = float(prev_e_sum[c] - cur_e_sum[c]) * inv_n;
                dc_corr[c] = std::clamp(a_dc * delta_m, -0.012f, 0.012f);
            }
        }

        // 2. Sub-pixel bilinear warped + TAA-tolerant per-cell temporal EMA:
        //    Constant (dx_f, dy_f) gives constant bilinear weights across the entire frame.
        const float eff_alpha = std::clamp(max_alpha * 2.15f, 0.0f, 0.68f);
        const int iy_shift = int(std::floor(-dy_f));
        const int ix_shift = int(std::floor(-dx_f));
        const float fy = (-dy_f) - float(iy_shift);
        const float fx = (-dx_f) - float(ix_shift);
        const bool bilinear_y = fy > 1e-4f;
        const bool bilinear_x = fx > 1e-4f;
        const float w00 = (1.0f - fx) * (1.0f - fy);
        const float w01 = fx * (1.0f - fy);
        const float w10 = (1.0f - fx) * fy;
        const float w11 = fx * fy;
        constexpr float kTaaFloor = 0.015f;
        constexpr float kGateSlope = 16.0f;
        constexpr float kEdKnee = 8.0f / 255.0f;
        constexpr float kEdSlope = 0.08f * 255.0f;

        pool.parallel_for([&](int band, int bands) {
            const int r0 = (grid_h_ * band) / bands;
            const int r1 = (grid_h_ * (band + 1)) / bands;
            const float32x4_t v_zero = vdupq_n_f32(0.0f);
            const float32x4_t v_one = vdupq_n_f32(1.0f);
            const float32x4_t v_025 = vdupq_n_f32(0.25f);
            const float32x4_t v_third = vdupq_n_f32(1.0f / 3.0f);
            const float32x4_t v_taa = vdupq_n_f32(kTaaFloor);
            const float32x4_t v_gslope = vdupq_n_f32(kGateSlope);
            const float32x4_t v_eknee = vdupq_n_f32(kEdKnee);
            const float32x4_t v_eslope = vdupq_n_f32(kEdSlope);
            const float32x4_t v_alpha = vdupq_n_f32(eff_alpha);
            const float32x4_t v_dc0 = vdupq_n_f32(dc_corr[0]);
            const float32x4_t v_dc1 = vdupq_n_f32(dc_corr[1]);
            const float32x4_t v_dc2 = vdupq_n_f32(dc_corr[2]);
            const float16x4_t v_zero_h = vdup_n_f16((__fp16)0.0f);
            const int max_ix_valid = grid_w_ - (bilinear_x ? 2 : 1);

            for (int r = r0; r < r1; ++r) {
                const float* cp_row = cur_proxy + size_t(r) * size_t(grid_w_) * 3;
                float* ed_row = dst_edit + size_t(r) * size_t(grid_w_) * 3;
                __fp16* fp16_row = dst_fp16_rgba ? (dst_fp16_rgba + size_t(r) * size_t(grid_w_) * 4) : nullptr;
                const int sy0 = r + iy_shift;
                const int sy1 = bilinear_y ? (sy0 + 1) : sy0;
                const bool row_ok = (sy0 >= 0 && sy1 < grid_h_);
                const float* pp0 = row_ok ? (prev_proxy + size_t(sy0) * size_t(grid_w_) * 3) : nullptr;
                const float* pp1 = row_ok ? (prev_proxy + size_t(sy1) * size_t(grid_w_) * 3) : nullptr;
                const float* pe0 = row_ok ? (prev_edit + size_t(sy0) * size_t(grid_w_) * 3) : nullptr;
                const float* pe1 = row_ok ? (prev_edit + size_t(sy1) * size_t(grid_w_) * 3) : nullptr;

                int c = 0;
                for (; c + 4 <= grid_w_; c += 4) {
                    float32x4x3_t e = vld3q_f32(ed_row + c * 3);
                    e.val[0] = vaddq_f32(e.val[0], v_dc0);
                    e.val[1] = vaddq_f32(e.val[1], v_dc1);
                    e.val[2] = vaddq_f32(e.val[2], v_dc2);
                    const int sx0 = c + ix_shift;
                    if (row_ok && sx0 >= 0 && (sx0 + 3) <= max_ix_valid) {
                        const float32x4x3_t cp = vld3q_f32(cp_row + c * 3);
                        float32x4x3_t pp, pe;
                        if (!bilinear_x && !bilinear_y) {
                            pp = vld3q_f32(pp0 + sx0 * 3);
                            pe = vld3q_f32(pe0 + sx0 * 3);
                        } else {
                            const float32x4x3_t p00 = vld3q_f32(pp0 + sx0 * 3);
                            const float32x4x3_t p01 = bilinear_x ? vld3q_f32(pp0 + (sx0 + 1) * 3) : p00;
                            const float32x4x3_t p10 = bilinear_y ? vld3q_f32(pp1 + sx0 * 3) : p00;
                            const float32x4x3_t p11 = (bilinear_x && bilinear_y) ? vld3q_f32(pp1 + (sx0 + 1) * 3)
                                                    : (bilinear_x ? p01 : p10);
                            const float32x4x3_t e00 = vld3q_f32(pe0 + sx0 * 3);
                            const float32x4x3_t e01 = bilinear_x ? vld3q_f32(pe0 + (sx0 + 1) * 3) : e00;
                            const float32x4x3_t e10 = bilinear_y ? vld3q_f32(pe1 + sx0 * 3) : e00;
                            const float32x4x3_t e11 = (bilinear_x && bilinear_y) ? vld3q_f32(pe1 + (sx0 + 1) * 3)
                                                    : (bilinear_x ? e01 : e10);
                            for (int ch = 0; ch < 3; ++ch) {
                                pp.val[ch] = vfmaq_n_f32(vfmaq_n_f32(vfmaq_n_f32(vmulq_n_f32(p00.val[ch], w00),
                                                                                 p01.val[ch], w01),
                                                                     p10.val[ch], w10),
                                                         p11.val[ch], w11);
                                pe.val[ch] = vfmaq_n_f32(vfmaq_n_f32(vfmaq_n_f32(vmulq_n_f32(e00.val[ch], w00),
                                                                                 e01.val[ch], w01),
                                                                     e10.val[ch], w10),
                                                         e11.val[ch], w11);
                            }
                        }
                        const float32x4_t md = vaddq_f32(
                            vaddq_f32(vabdq_f32(cp.val[0], pp.val[0]), vabdq_f32(cp.val[1], pp.val[1])),
                            vabdq_f32(cp.val[2], pp.val[2]));
                        const float32x4_t md_eff = vmaxq_f32(v_zero, vsubq_f32(md, v_taa));
                        const float32x4_t gate = vminq_f32(v_one, vmaxq_f32(v_zero, vfmsq_f32(v_one, md_eff, v_gslope)));
                        const float32x4_t ed_diff = vmulq_f32(
                            vaddq_f32(vaddq_f32(vabdq_f32(e.val[0], pe.val[0]), vabdq_f32(e.val[1], pe.val[1])),
                                      vabdq_f32(e.val[2], pe.val[2])),
                            v_third);
                        const float32x4_t ed_guard = vminq_f32(
                            v_one, vmaxq_f32(v_025, vfmsq_f32(v_one, vmaxq_f32(v_zero, vsubq_f32(ed_diff, v_eknee)), v_eslope)));
                        const float32x4_t a = vmulq_f32(vmulq_f32(v_alpha, vmulq_f32(gate, gate)), ed_guard);
                        e.val[0] = vfmaq_f32(e.val[0], vsubq_f32(pe.val[0], e.val[0]), a);
                        e.val[1] = vfmaq_f32(e.val[1], vsubq_f32(pe.val[1], e.val[1]), a);
                        e.val[2] = vfmaq_f32(e.val[2], vsubq_f32(pe.val[2], e.val[2]), a);
                    } else if (row_ok && (sx0 + 3) >= 0 && sx0 <= max_ix_valid) {
                        float er4[4], eg4[4], eb4[4];
                        vst1q_f32(er4, e.val[0]); vst1q_f32(eg4, e.val[1]); vst1q_f32(eb4, e.val[2]);
                        for (int lane = 0; lane < 4; ++lane) {
                            const int sx = sx0 + lane;
                            if (sx < 0 || sx > max_ix_valid) continue;
                            const int sx1 = bilinear_x ? (sx + 1) : sx;
                            float pr_w[3], pe_w[3];
                            for (int ch = 0; ch < 3; ++ch) {
                                pr_w[ch] = w00 * pp0[sx * 3 + ch] + w01 * pp0[sx1 * 3 + ch] +
                                           w10 * pp1[sx * 3 + ch] + w11 * pp1[sx1 * 3 + ch];
                                pe_w[ch] = w00 * pe0[sx * 3 + ch] + w01 * pe0[sx1 * 3 + ch] +
                                           w10 * pe1[sx * 3 + ch] + w11 * pe1[sx1 * 3 + ch];
                            }
                            const float* cp = cp_row + (c + lane) * 3;
                            const float md = std::fabs(cp[0] - pr_w[0]) + std::fabs(cp[1] - pr_w[1]) + std::fabs(cp[2] - pr_w[2]);
                            const float gate = std::clamp(1.0f - std::max(0.0f, md - kTaaFloor) * kGateSlope, 0.0f, 1.0f);
                            const float ed_d = (std::fabs(er4[lane] - pe_w[0]) + std::fabs(eg4[lane] - pe_w[1]) +
                                                std::fabs(eb4[lane] - pe_w[2])) * (1.0f / 3.0f);
                            const float ed_g = std::clamp(1.0f - std::max(0.0f, ed_d - kEdKnee) * kEdSlope, 0.25f, 1.0f);
                            const float a = eff_alpha * gate * gate * ed_g;
                            er4[lane] += a * (pe_w[0] - er4[lane]);
                            eg4[lane] += a * (pe_w[1] - eg4[lane]);
                            eb4[lane] += a * (pe_w[2] - eb4[lane]);
                        }
                        e.val[0] = vld1q_f32(er4); e.val[1] = vld1q_f32(eg4); e.val[2] = vld1q_f32(eb4);
                    }
                    vst3q_f32(ed_row + c * 3, e);
                    if (fp16_row) {
                        float16x4x4_t fout;
                        fout.val[0] = vcvt_f16_f32(e.val[0]);
                        fout.val[1] = vcvt_f16_f32(e.val[1]);
                        fout.val[2] = vcvt_f16_f32(e.val[2]);
                        fout.val[3] = v_zero_h;
                        vst4_f16(fp16_row + c * 4, fout);
                    }
                }
                for (; c < grid_w_; ++c) {
                    float er = ed_row[c * 3 + 0] + dc_corr[0];
                    float eg = ed_row[c * 3 + 1] + dc_corr[1];
                    float eb = ed_row[c * 3 + 2] + dc_corr[2];
                    const int sx = c + ix_shift;
                    if (row_ok && sx >= 0 && sx <= max_ix_valid) {
                        const int sx1 = bilinear_x ? (sx + 1) : sx;
                        float pr_w[3], pe_w[3];
                        for (int ch = 0; ch < 3; ++ch) {
                            pr_w[ch] = w00 * pp0[sx * 3 + ch] + w01 * pp0[sx1 * 3 + ch] +
                                       w10 * pp1[sx * 3 + ch] + w11 * pp1[sx1 * 3 + ch];
                            pe_w[ch] = w00 * pe0[sx * 3 + ch] + w01 * pe0[sx1 * 3 + ch] +
                                       w10 * pe1[sx * 3 + ch] + w11 * pe1[sx1 * 3 + ch];
                        }
                        const float* cp = cp_row + c * 3;
                        const float md = std::fabs(cp[0] - pr_w[0]) + std::fabs(cp[1] - pr_w[1]) + std::fabs(cp[2] - pr_w[2]);
                        const float gate = std::clamp(1.0f - std::max(0.0f, md - kTaaFloor) * kGateSlope, 0.0f, 1.0f);
                        const float ed_d = (std::fabs(er - pe_w[0]) + std::fabs(eg - pe_w[1]) + std::fabs(eb - pe_w[2])) * (1.0f / 3.0f);
                        const float ed_g = std::clamp(1.0f - std::max(0.0f, ed_d - kEdKnee) * kEdSlope, 0.25f, 1.0f);
                        const float a = eff_alpha * gate * gate * ed_g;
                        er += a * (pe_w[0] - er);
                        eg += a * (pe_w[1] - eg);
                        eb += a * (pe_w[2] - eb);
                    }
                    ed_row[c * 3 + 0] = er; ed_row[c * 3 + 1] = eg; ed_row[c * 3 + 2] = eb;
                    if (fp16_row) {
                        __fp16* fdst = fp16_row + c * 4;
                        fdst[0] = (__fp16)er; fdst[1] = (__fp16)eg; fdst[2] = (__fp16)eb; fdst[3] = (__fp16)0.0f;
                    }
                }
            }
        });
    }

    // Single-pass fused U16 dequant + white-point + input-change-gated global DC damping +
    // sub-pixel bilinear warped TAA-tolerant temporal EMA (supports both uniform & foveated grids
    // and continuous fast-pan DC hold, eliminating the second full-grid RAM pass).
    template<int WpMode, bool Foveated>
    void decode_antiflicker_fused_impl(const uint16_t* src_npu_u16,
                                       const float* add_proxy_ptr,
                                       const float* base_proxy_ptr,
                                       const float* prev_proxy_ptr,
                                       const float* prev_edit_ptr,
                                       float* dst_edit_ptr,
                                       bool matched,
                                       float dx_f,
                                       float dy_f,
                                       float max_alpha,
                                       returnal_fast::ThreadPool& pool,
                                       __fp16* dst_fp16_rgba = nullptr) const {
        const float sc025 = 0.25f * W_.out_scale;
        const float zp = float(W_.out_zp);
        const float wp = white_point_scale_;
        const float inv_wp = 1.0f / wp;
        const float wp_g = std::max(1.0f, white_point_boost_);
        const float inv_wp_g = 1.0f / wp_g;
        const float wp_knee = white_point_knee_;

        // 1. Precompute 1D separable previous-grid warp LUTs when foveated (O(W+H), ~4 us, ~3 KB).
        std::vector<int> fov_sx, fov_sy;
        std::vector<float> fov_fx, fov_fy;
        if constexpr (Foveated) {
            if (matched) {
                fov_sx.resize(size_t(grid_w_), -1);
                fov_fx.resize(size_t(grid_w_), 0.0f);
                fov_sy.resize(size_t(grid_h_), -1);
                fov_fy.resize(size_t(grid_h_), 0.0f);
                for (int c = 0; c < grid_w_; ++c) {
                    const int fc = std::clamp(c - off_x_, 0, fit_w_ - 1);
                    const double ref_x = foveated_layout_.x.transform(double(fc) + 0.5, true);
                    const double prev_ref = ref_x - double(dx_f);
                    if (prev_ref >= 0.0 && prev_ref <= double(foveated_layout_.x.reference)) {
                        const double gx = double(off_x_) + foveated_layout_.x.transform(prev_ref, false) - 0.5;
                        const int ix = int(std::floor(gx));
                        const float fx = float(gx - double(ix));
                        if (ix >= 0 && ix + (fx > 1e-4f ? 1 : 0) < grid_w_) {
                            fov_sx[size_t(c)] = ix;
                            fov_fx[size_t(c)] = fx;
                        }
                    }
                }
                for (int r = 0; r < grid_h_; ++r) {
                    const int fr = std::clamp(r - off_y_, 0, fit_h_ - 1);
                    const double ref_y = foveated_layout_.y.transform(double(fr) + 0.5, true);
                    const double prev_ref = ref_y - double(dy_f);
                    if (prev_ref >= 0.0 && prev_ref <= double(foveated_layout_.y.reference)) {
                        const double gy = double(off_y_) + foveated_layout_.y.transform(prev_ref, false) - 0.5;
                        const int iy = int(std::floor(gy));
                        const float fy = float(gy - double(iy));
                        if (iy >= 0 && iy + (fy > 1e-4f ? 1 : 0) < grid_h_) {
                            fov_sy[size_t(r)] = iy;
                            fov_fy[size_t(r)] = fy;
                        }
                    }
                }
            }
        }

        const float eff_alpha = matched ? std::clamp(max_alpha * 2.15f, 0.0f, 0.68f) : 0.0f;
        const int iy_shift = int(std::floor(-dy_f));
        const int ix_shift = int(std::floor(-dx_f));
        const float fy_u = (-dy_f) - float(iy_shift);
        const float fx_u = (-dx_f) - float(ix_shift);
        const bool bilinear_y = fy_u > 1e-4f;
        const bool bilinear_x = fx_u > 1e-4f;
        const float w00_u = (1.0f - fx_u) * (1.0f - fy_u);
        const float w01_u = fx_u * (1.0f - fy_u);
        const float w10_u = (1.0f - fx_u) * fy_u;
        const float w11_u = fx_u * fy_u;
        constexpr float kTaaFloor = 0.015f;
        constexpr float kGateSlope = 16.0f;
        constexpr float kEdKnee = 8.0f / 255.0f;
        constexpr float kEdSlope = 0.08f * 255.0f;
        const int max_ix_valid = grid_w_ - (bilinear_x ? 2 : 1);

        // 2. Sparse screen-area-weighted interior DC mean (~1.3% of cells in L1, ~15 us; ZERO full-grid pass).
        //    Weighting each cell by its screen-area Jacobian (exact 1 on uniform grids; exact
        //    d(ref_x)*d(ref_y) on foveated grids) guarantees the DC anchor tracks true screen-space
        //    luminance on BOTH uniform and foveated presets without over-weighting the central fovea.
        const int my = Foveated ? std::max(1, grid_h_ / 32) : std::max(1, grid_h_ / 12);
        const int mx = Foveated ? std::max(1, grid_w_ / 32) : std::max(1, grid_w_ / 12);
        const int step_y = std::max(1, (grid_h_ - 2 * my) / 48);
        const int step_x = std::max(1, (grid_w_ - 2 * mx) / 64);
        double cur_p_sum[3]{}, prev_p_sum[3]{}, cur_e_sum[3]{}, prev_e_sum[3]{};
        double w_total = 0.0;
        for (int y = my; y < grid_h_ - my; y += step_y) {
            double wy = 1.0;
            if constexpr (Foveated) {
                const int fy_i = std::clamp(y - off_y_, 0, fit_h_ - 1);
                wy = std::max(0.25, foveated_layout_.y.transform(double(fy_i) + 1.0, true) -
                                    foveated_layout_.y.transform(double(fy_i), true));
            }
            const uint16_t* qrow = src_npu_u16 + (size_t(y) * size_t(field_w_)) * 4;
            const size_t row_off = size_t(y) * size_t(grid_w_) * 3;
            const float* pa = add_proxy_ptr + row_off;
            const float* pb = base_proxy_ptr + row_off;
            const float* pp = prev_proxy_ptr + row_off;
            const float* pe = prev_edit_ptr + row_off;
            for (int x = mx; x < grid_w_ - mx; x += step_x) {
                double wxy = wy;
                if constexpr (Foveated) {
                    const int fx_i = std::clamp(x - off_x_, 0, fit_w_ - 1);
                    const double wx = std::max(0.25, foveated_layout_.x.transform(double(fx_i) + 1.0, true) -
                                                     foveated_layout_.x.transform(double(fx_i), true));
                    wxy *= wx;
                }
                const int k = x * 3;
                const uint16_t* q = qrow + x * 4;
                for (int ch = 0; ch < 3; ++ch) {
                    const float h025 = (float(q[ch]) - zp) * sc025;
                    float ev;
                    if constexpr (WpMode == 1) {
                        ev = white_point_edit_scalar(pa[k + ch], pb[k + ch], h025, wp, inv_wp, wp_g, wp_knee);
                    } else if constexpr (WpMode == 2 || WpMode == 3) {
                        ev = white_point_edit_legacy_scalar(pa[k + ch], pb[k + ch], h025, wp, inv_wp);
                    } else {
                        ev = std::clamp(pa[k + ch] + h025, 0.0f, 1.0f) - pb[k + ch];
                    }
                    cur_p_sum[ch] += wxy * double(pb[k + ch]);
                    prev_p_sum[ch] += wxy * double(pp[k + ch]);
                    cur_e_sum[ch] += wxy * double(ev);
                    prev_e_sum[ch] += wxy * double(pe[k + ch]);
                }
                w_total += wxy;
            }
        }
        float dc_corr[3]{0.0f, 0.0f, 0.0f};
        if (w_total > 0.0) {
            const float inv_n = float(1.0 / w_total);
            const float src_dc =
                std::fabs(float(cur_p_sum[0] - prev_p_sum[0]) * inv_n) +
                std::fabs(float(cur_p_sum[1] - prev_p_sum[1]) * inv_n) +
                std::fabs(float(cur_p_sum[2] - prev_p_sum[2]) * inv_n);
            const float dc_gate = std::clamp(1.0f - std::max(0.0f, src_dc - 0.008f) * 16.0f, 0.0f, 1.0f);
            const float a_dc = 0.88f * dc_gate;
            for (int ch = 0; ch < 3; ++ch) {
                const float delta_m = float(prev_e_sum[ch] - cur_e_sum[ch]) * inv_n;
                dc_corr[ch] = std::clamp(a_dc * delta_m, -0.020f, 0.020f);
            }
        }

        // 3. Single fused parallel NEON pass: dequant -> WP -> DC -> warped TAA-EMA -> write once!
        pool.parallel_for([&](int band, int bands) {
            const int r0 = (grid_h_ * band) / bands;
            const int r1 = (grid_h_ * (band + 1)) / bands;
            const float32x4_t v_zp = vdupq_n_f32(zp);
            const float32x4_t v_sc025 = vdupq_n_f32(sc025);
            const float32x4_t v_wp = vdupq_n_f32(wp);
            const float32x4_t v_inv_wp = vdupq_n_f32(inv_wp);
            const float32x4_t v_wp_g = vdupq_n_f32(wp_g);
            const float32x4_t v_inv_wp_g = vdupq_n_f32(inv_wp_g);
            const float32x4_t v_wp_knee = vdupq_n_f32(wp_knee);
            const float32x4_t v_zero = vdupq_n_f32(0.0f);
            const float32x4_t v_one = vdupq_n_f32(1.0f);
            const float32x4_t v_025 = vdupq_n_f32(0.25f);
            const float32x4_t v_third = vdupq_n_f32(1.0f / 3.0f);
            const float32x4_t v_taa = vdupq_n_f32(kTaaFloor);
            const float32x4_t v_gslope = vdupq_n_f32(kGateSlope);
            const float32x4_t v_eknee = vdupq_n_f32(kEdKnee);
            const float32x4_t v_eslope = vdupq_n_f32(kEdSlope);
            const float32x4_t v_alpha = vdupq_n_f32(eff_alpha);
            const float32x4_t v_dc0 = vdupq_n_f32(dc_corr[0]);
            const float32x4_t v_dc1 = vdupq_n_f32(dc_corr[1]);
            const float32x4_t v_dc2 = vdupq_n_f32(dc_corr[2]);
            const float16x4_t v_zero_h = vdup_n_f16((__fp16)0.0f);

            for (int r = r0; r < r1; ++r) {
                const uint16_t* qrow = src_npu_u16 + (size_t(r) * size_t(field_w_)) * 4;
                const float* padd = add_proxy_ptr + (size_t(r) * size_t(grid_w_)) * 3;
                const float* pbas = base_proxy_ptr + (size_t(r) * size_t(grid_w_)) * 3;
                float* ed_row = dst_edit_ptr + (size_t(r) * size_t(grid_w_)) * 3;
                __fp16* fp16_row = dst_fp16_rgba ? (dst_fp16_rgba + (size_t(r) * size_t(grid_w_)) * 4) : nullptr;

                int sy0 = -1, sy1 = -1;
                float row_fy = 0.0f;
                bool row_ok = false;
                if (matched) {
                    if constexpr (Foveated) {
                        sy0 = fov_sy[size_t(r)];
                        row_fy = fov_fy[size_t(r)];
                        sy1 = (sy0 >= 0 && row_fy > 1e-4f) ? (sy0 + 1) : sy0;
                        row_ok = (sy0 >= 0 && sy1 < grid_h_);
                    } else {
                        sy0 = r + iy_shift;
                        sy1 = bilinear_y ? (sy0 + 1) : sy0;
                        row_ok = (sy0 >= 0 && sy1 < grid_h_);
                    }
                }
                const float* pp0 = row_ok ? (prev_proxy_ptr + size_t(sy0) * size_t(grid_w_) * 3) : nullptr;
                const float* pp1 = row_ok ? (prev_proxy_ptr + size_t(sy1) * size_t(grid_w_) * 3) : nullptr;
                const float* pe0 = row_ok ? (prev_edit_ptr + size_t(sy0) * size_t(grid_w_) * 3) : nullptr;
                const float* pe1 = row_ok ? (prev_edit_ptr + size_t(sy1) * size_t(grid_w_) * 3) : nullptr;

                int c = 0;
                for (; c + 8 <= grid_w_; c += 8) {
                    const uint16x8x4_t q4 = vld4q_u16(qrow + c * 4);
                    auto deq4 = [&](uint16x4_t u4) {
                        return vmulq_f32(vsubq_f32(vcvtq_f32_u32(vmovl_u16(u4)), v_zp), v_sc025);
                    };
                    auto proc4 = [&](int off, uint16x4_t q0, uint16x4_t q1, uint16x4_t q2) {
                        const int col = c + off;
                        const float32x4x3_t pa = vld3q_f32(padd + col * 3);
                        const float32x4x3_t pb = (add_proxy_ptr == base_proxy_ptr) ? pa : vld3q_f32(pbas + col * 3);
                        float32x4x3_t e;
                        if constexpr (WpMode == 1) {
                            white_point_edit_rgb3_f32(pa, pb, deq4(q0), deq4(q1), deq4(q2),
                                                      v_wp, v_inv_wp, v_wp_g, v_inv_wp_g, v_wp_knee,
                                                      e.val[0], e.val[1], e.val[2]);
                        } else if constexpr (WpMode == 2 || WpMode == 3) {
                            white_point_edit_legacy_rgb3_f32<WpMode == 3>(pa, pb, deq4(q0), deq4(q1), deq4(q2),
                                                                          v_wp, v_inv_wp, e.val[0], e.val[1], e.val[2]);
                        } else {
                            e.val[0] = vsubq_f32(vminq_f32(vmaxq_f32(vaddq_f32(pa.val[0], deq4(q0)), v_zero), v_one), pb.val[0]);
                            e.val[1] = vsubq_f32(vminq_f32(vmaxq_f32(vaddq_f32(pa.val[1], deq4(q1)), v_zero), v_one), pb.val[1]);
                            e.val[2] = vsubq_f32(vminq_f32(vmaxq_f32(vaddq_f32(pa.val[2], deq4(q2)), v_zero), v_one), pb.val[2]);
                        }
                        e.val[0] = vaddq_f32(e.val[0], v_dc0);
                        e.val[1] = vaddq_f32(e.val[1], v_dc1);
                        e.val[2] = vaddq_f32(e.val[2], v_dc2);

                        if (row_ok) {
                            if constexpr (!Foveated) {
                                const int sx0 = col + ix_shift;
                                if (sx0 >= 0 && (sx0 + 3) <= max_ix_valid) {
                                    float32x4x3_t pp, pe;
                                    if (!bilinear_x && !bilinear_y) {
                                        pp = vld3q_f32(pp0 + sx0 * 3);
                                        pe = vld3q_f32(pe0 + sx0 * 3);
                                    } else {
                                        const float32x4x3_t p00 = vld3q_f32(pp0 + sx0 * 3);
                                        const float32x4x3_t p01 = bilinear_x ? vld3q_f32(pp0 + (sx0 + 1) * 3) : p00;
                                        const float32x4x3_t p10 = bilinear_y ? vld3q_f32(pp1 + sx0 * 3) : p00;
                                        const float32x4x3_t p11 = (bilinear_x && bilinear_y) ? vld3q_f32(pp1 + (sx0 + 1) * 3)
                                                                : (bilinear_x ? p01 : p10);
                                        const float32x4x3_t e00 = vld3q_f32(pe0 + sx0 * 3);
                                        const float32x4x3_t e01 = bilinear_x ? vld3q_f32(pe0 + (sx0 + 1) * 3) : e00;
                                        const float32x4x3_t e10 = bilinear_y ? vld3q_f32(pe1 + sx0 * 3) : e00;
                                        const float32x4x3_t e11 = (bilinear_x && bilinear_y) ? vld3q_f32(pe1 + (sx0 + 1) * 3)
                                                                : (bilinear_x ? e01 : e10);
                                        for (int ch = 0; ch < 3; ++ch) {
                                            pp.val[ch] = vfmaq_n_f32(vfmaq_n_f32(vfmaq_n_f32(vmulq_n_f32(p00.val[ch], w00_u),
                                                                                             p01.val[ch], w01_u),
                                                                                 p10.val[ch], w10_u),
                                                                     p11.val[ch], w11_u);
                                            pe.val[ch] = vfmaq_n_f32(vfmaq_n_f32(vfmaq_n_f32(vmulq_n_f32(e00.val[ch], w00_u),
                                                                                             e01.val[ch], w01_u),
                                                                                 e10.val[ch], w10_u),
                                                                     e11.val[ch], w11_u);
                                        }
                                    }
                                    const float32x4_t md = vaddq_f32(
                                        vaddq_f32(vabdq_f32(pb.val[0], pp.val[0]), vabdq_f32(pb.val[1], pp.val[1])),
                                        vabdq_f32(pb.val[2], pp.val[2]));
                                    const float32x4_t md_eff = vmaxq_f32(v_zero, vsubq_f32(md, v_taa));
                                    const float32x4_t gate = vminq_f32(v_one, vmaxq_f32(v_zero, vfmsq_f32(v_one, md_eff, v_gslope)));
                                    const float32x4_t ed_diff = vmulq_f32(
                                        vaddq_f32(vaddq_f32(vabdq_f32(e.val[0], pe.val[0]), vabdq_f32(e.val[1], pe.val[1])),
                                                  vabdq_f32(e.val[2], pe.val[2])),
                                        v_third);
                                    const float32x4_t ed_guard = vminq_f32(
                                        v_one, vmaxq_f32(v_025, vfmsq_f32(v_one, vmaxq_f32(v_zero, vsubq_f32(ed_diff, v_eknee)), v_eslope)));
                                    const float32x4_t a = vmulq_f32(vmulq_f32(v_alpha, vmulq_f32(gate, gate)), ed_guard);
                                    e.val[0] = vfmaq_f32(e.val[0], vsubq_f32(pe.val[0], e.val[0]), a);
                                    e.val[1] = vfmaq_f32(e.val[1], vsubq_f32(pe.val[1], e.val[1]), a);
                                    e.val[2] = vfmaq_f32(e.val[2], vsubq_f32(pe.val[2], e.val[2]), a);
                                } else if ((sx0 + 3) >= 0 && sx0 <= max_ix_valid) {
                                    float er4[4], eg4[4], eb4[4];
                                    vst1q_f32(er4, e.val[0]); vst1q_f32(eg4, e.val[1]); vst1q_f32(eb4, e.val[2]);
                                    for (int lane = 0; lane < 4; ++lane) {
                                        const int sx = sx0 + lane;
                                        if (sx < 0 || sx > max_ix_valid) continue;
                                        const int sx1 = bilinear_x ? (sx + 1) : sx;
                                        float pr_w[3], pe_w[3];
                                        for (int ch = 0; ch < 3; ++ch) {
                                            pr_w[ch] = w00_u * pp0[sx * 3 + ch] + w01_u * pp0[sx1 * 3 + ch] +
                                                       w10_u * pp1[sx * 3 + ch] + w11_u * pp1[sx1 * 3 + ch];
                                            pe_w[ch] = w00_u * pe0[sx * 3 + ch] + w01_u * pe0[sx1 * 3 + ch] +
                                                       w10_u * pe1[sx * 3 + ch] + w11_u * pe1[sx1 * 3 + ch];
                                        }
                                        const float* cp = pbas + (col + lane) * 3;
                                        const float md = std::fabs(cp[0] - pr_w[0]) + std::fabs(cp[1] - pr_w[1]) + std::fabs(cp[2] - pr_w[2]);
                                        const float gate = std::clamp(1.0f - std::max(0.0f, md - kTaaFloor) * kGateSlope, 0.0f, 1.0f);
                                        const float ed_d = (std::fabs(er4[lane] - pe_w[0]) + std::fabs(eg4[lane] - pe_w[1]) +
                                                            std::fabs(eb4[lane] - pe_w[2])) * (1.0f / 3.0f);
                                        const float ed_g = std::clamp(1.0f - std::max(0.0f, ed_d - kEdKnee) * kEdSlope, 0.25f, 1.0f);
                                        const float a = eff_alpha * gate * gate * ed_g;
                                        er4[lane] += a * (pe_w[0] - er4[lane]);
                                        eg4[lane] += a * (pe_w[1] - eg4[lane]);
                                        eb4[lane] += a * (pe_w[2] - eb4[lane]);
                                    }
                                    e.val[0] = vld1q_f32(er4); e.val[1] = vld1q_f32(eg4); e.val[2] = vld1q_f32(eb4);
                                }
                            } else {
                                float er4[4], eg4[4], eb4[4];
                                vst1q_f32(er4, e.val[0]); vst1q_f32(eg4, e.val[1]); vst1q_f32(eb4, e.val[2]);
                                const float wy0 = 1.0f - row_fy, wy1 = row_fy;
                                for (int lane = 0; lane < 4; ++lane) {
                                    const int lc = col + lane;
                                    const int sx = fov_sx[size_t(lc)];
                                    if (sx < 0) continue;
                                    const float lfx = fov_fx[size_t(lc)];
                                    const int sx1 = (lfx > 1e-4f) ? (sx + 1) : sx;
                                    const float w00 = (1.0f - lfx) * wy0, w01 = lfx * wy0;
                                    const float w10 = (1.0f - lfx) * wy1, w11 = lfx * wy1;
                                    float pr_w[3], pe_w[3];
                                    for (int ch = 0; ch < 3; ++ch) {
                                        pr_w[ch] = w00 * pp0[sx * 3 + ch] + w01 * pp0[sx1 * 3 + ch] +
                                                   w10 * pp1[sx * 3 + ch] + w11 * pp1[sx1 * 3 + ch];
                                        pe_w[ch] = w00 * pe0[sx * 3 + ch] + w01 * pe0[sx1 * 3 + ch] +
                                                   w10 * pe1[sx * 3 + ch] + w11 * pe1[sx1 * 3 + ch];
                                    }
                                    const float* cp = pbas + lc * 3;
                                    const float md = std::fabs(cp[0] - pr_w[0]) + std::fabs(cp[1] - pr_w[1]) + std::fabs(cp[2] - pr_w[2]);
                                    const float gate = std::clamp(1.0f - std::max(0.0f, md - kTaaFloor) * kGateSlope, 0.0f, 1.0f);
                                    const float ed_d = (std::fabs(er4[lane] - pe_w[0]) + std::fabs(eg4[lane] - pe_w[1]) +
                                                        std::fabs(eb4[lane] - pe_w[2])) * (1.0f / 3.0f);
                                    const float ed_g = std::clamp(1.0f - std::max(0.0f, ed_d - kEdKnee) * kEdSlope, 0.25f, 1.0f);
                                    const float a = eff_alpha * gate * gate * ed_g;
                                    er4[lane] += a * (pe_w[0] - er4[lane]);
                                    eg4[lane] += a * (pe_w[1] - eg4[lane]);
                                    eb4[lane] += a * (pe_w[2] - eb4[lane]);
                                }
                                e.val[0] = vld1q_f32(er4); e.val[1] = vld1q_f32(eg4); e.val[2] = vld1q_f32(eb4);
                            }
                        }

                        vst3q_f32(ed_row + col * 3, e);
                        if (fp16_row) {
                            float16x4x4_t fout;
                            fout.val[0] = vcvt_f16_f32(e.val[0]);
                            fout.val[1] = vcvt_f16_f32(e.val[1]);
                            fout.val[2] = vcvt_f16_f32(e.val[2]);
                            fout.val[3] = v_zero_h;
                            vst4_f16(fp16_row + col * 4, fout);
                        }
                    };
                    proc4(0, vget_low_u16(q4.val[0]), vget_low_u16(q4.val[1]), vget_low_u16(q4.val[2]));
                    proc4(4, vget_high_u16(q4.val[0]), vget_high_u16(q4.val[1]), vget_high_u16(q4.val[2]));
                }
                for (; c < grid_w_; ++c) {
                    const uint16_t* q = qrow + c * 4;
                    float ev[3];
                    for (int ch = 0; ch < 3; ++ch) {
                        const float h025 = (float(q[ch]) - zp) * sc025;
                        float base_ev;
                        if constexpr (WpMode == 1) {
                            base_ev = white_point_edit_scalar(padd[c * 3 + ch], pbas[c * 3 + ch], h025, wp, inv_wp, wp_g, wp_knee);
                        } else if constexpr (WpMode == 2 || WpMode == 3) {
                            base_ev = white_point_edit_legacy_scalar(padd[c * 3 + ch], pbas[c * 3 + ch], h025, wp, inv_wp);
                        } else {
                            base_ev = std::clamp(padd[c * 3 + ch] + h025, 0.0f, 1.0f) - pbas[c * 3 + ch];
                        }
                        ev[ch] = base_ev + dc_corr[ch];
                    }
                    if (row_ok) {
                        int sx = -1, sx1 = -1;
                        float w00 = 0, w01 = 0, w10 = 0, w11 = 0;
                        if constexpr (!Foveated) {
                            sx = c + ix_shift;
                            if (sx >= 0 && sx <= max_ix_valid) {
                                sx1 = bilinear_x ? (sx + 1) : sx;
                                w00 = w00_u; w01 = w01_u; w10 = w10_u; w11 = w11_u;
                            } else sx = -1;
                        } else {
                            sx = fov_sx[size_t(c)];
                            if (sx >= 0) {
                                const float lfx = fov_fx[size_t(c)];
                                sx1 = (lfx > 1e-4f) ? (sx + 1) : sx;
                                w00 = (1.0f - lfx) * (1.0f - row_fy); w01 = lfx * (1.0f - row_fy);
                                w10 = (1.0f - lfx) * row_fy;          w11 = lfx * row_fy;
                            }
                        }
                        if (sx >= 0) {
                            float pr_w[3], pe_w[3];
                            for (int ch = 0; ch < 3; ++ch) {
                                pr_w[ch] = w00 * pp0[sx * 3 + ch] + w01 * pp0[sx1 * 3 + ch] +
                                           w10 * pp1[sx * 3 + ch] + w11 * pp1[sx1 * 3 + ch];
                                pe_w[ch] = w00 * pe0[sx * 3 + ch] + w01 * pe0[sx1 * 3 + ch] +
                                           w10 * pe1[sx * 3 + ch] + w11 * pe1[sx1 * 3 + ch];
                            }
                            const float* cp = pbas + c * 3;
                            const float md = std::fabs(cp[0] - pr_w[0]) + std::fabs(cp[1] - pr_w[1]) + std::fabs(cp[2] - pr_w[2]);
                            const float gate = std::clamp(1.0f - std::max(0.0f, md - kTaaFloor) * kGateSlope, 0.0f, 1.0f);
                            const float ed_d = (std::fabs(ev[0] - pe_w[0]) + std::fabs(ev[1] - pe_w[1]) +
                                                std::fabs(ev[2] - pe_w[2])) * (1.0f / 3.0f);
                            const float ed_g = std::clamp(1.0f - std::max(0.0f, ed_d - kEdKnee) * kEdSlope, 0.25f, 1.0f);
                            const float a = eff_alpha * gate * gate * ed_g;
                            for (int ch = 0; ch < 3; ++ch) ev[ch] += a * (pe_w[ch] - ev[ch]);
                        }
                    }
                    ed_row[c * 3 + 0] = ev[0]; ed_row[c * 3 + 1] = ev[1]; ed_row[c * 3 + 2] = ev[2];
                    if (fp16_row) {
                        __fp16* fdst = fp16_row + c * 4;
                        fdst[0] = (__fp16)ev[0]; fdst[1] = (__fp16)ev[1]; fdst[2] = (__fp16)ev[2]; fdst[3] = (__fp16)0.0f;
                    }
                }
            }
        });
    }

    void decode_pure_u16_neon(const uint16_t* src_npu_u16,
                              const float* add_proxy_ptr,
                              const float* base_proxy_ptr,
                              const float* prev_proxy_ptr,
                              const float* prev_edit_ptr,
                              float* dst_edit_ptr,
                              bool use_temp,
                              float max_alpha,
                              returnal_fast::ThreadPool& pool,
                              __fp16* dst_fp16_rgba = nullptr) const {
        int dx = 0, dy = 0;
        if (use_temp && anti_flicker_temporal_) {
            float sub_dx = 0.0f, sub_dy = 0.0f;
            const bool matched = estimate_shift_data(prev_proxy_ptr, base_proxy_ptr, dx, dy, true,
                                                     pan::Mode::Guarded, nullptr, nullptr, &sub_dx, &sub_dy);
            const bool continuous = matched ||
                hexen::is_continuous_scene(prev_proxy_ptr, base_proxy_ptr, grid_w_, grid_h_);
            if (!continuous) {
                decode_history<false>(src_npu_u16, add_proxy_ptr, base_proxy_ptr, prev_proxy_ptr,
                                      prev_edit_ptr, dst_edit_ptr, false, 0.0f, 0, 0, pool, dst_fp16_rgba);
                return;
            }
            const float dx_f = float(dx) + sub_dx;
            const float dy_f = float(dy) + sub_dy;
            if (!uses_white_point_decode()) {
                if (foveated_grid_)
                    decode_antiflicker_fused_impl<0, true>(
                        src_npu_u16, add_proxy_ptr, base_proxy_ptr, prev_proxy_ptr, prev_edit_ptr,
                        dst_edit_ptr, matched, dx_f, dy_f, max_alpha, pool, dst_fp16_rgba);
                else
                    decode_antiflicker_fused_impl<0, false>(
                        src_npu_u16, add_proxy_ptr, base_proxy_ptr, prev_proxy_ptr, prev_edit_ptr,
                        dst_edit_ptr, matched, dx_f, dy_f, max_alpha, pool, dst_fp16_rgba);
            } else if (!legacy_bright_) {
                if (foveated_grid_)
                    decode_antiflicker_fused_impl<1, true>(
                        src_npu_u16, add_proxy_ptr, base_proxy_ptr, prev_proxy_ptr, prev_edit_ptr,
                        dst_edit_ptr, matched, dx_f, dy_f, max_alpha, pool, dst_fp16_rgba);
                else
                    decode_antiflicker_fused_impl<1, false>(
                        src_npu_u16, add_proxy_ptr, base_proxy_ptr, prev_proxy_ptr, prev_edit_ptr,
                        dst_edit_ptr, matched, dx_f, dy_f, max_alpha, pool, dst_fp16_rgba);
            } else if (white_point_scale_ > 1.001f) {
                if (foveated_grid_)
                    decode_antiflicker_fused_impl<3, true>(
                        src_npu_u16, add_proxy_ptr, base_proxy_ptr, prev_proxy_ptr, prev_edit_ptr,
                        dst_edit_ptr, matched, dx_f, dy_f, max_alpha, pool, dst_fp16_rgba);
                else
                    decode_antiflicker_fused_impl<3, false>(
                        src_npu_u16, add_proxy_ptr, base_proxy_ptr, prev_proxy_ptr, prev_edit_ptr,
                        dst_edit_ptr, matched, dx_f, dy_f, max_alpha, pool, dst_fp16_rgba);
            } else {
                if (foveated_grid_)
                    decode_antiflicker_fused_impl<2, true>(
                        src_npu_u16, add_proxy_ptr, base_proxy_ptr, prev_proxy_ptr, prev_edit_ptr,
                        dst_edit_ptr, matched, dx_f, dy_f, max_alpha, pool, dst_fp16_rgba);
                else
                    decode_antiflicker_fused_impl<2, false>(
                        src_npu_u16, add_proxy_ptr, base_proxy_ptr, prev_proxy_ptr, prev_edit_ptr,
                        dst_edit_ptr, matched, dx_f, dy_f, max_alpha, pool, dst_fp16_rgba);
            }
            return;
        }
        // A uniform pan is position-dependent in compressed coordinates.
        // Retain the normal static-pixel history gate, without a global shift.
        if (use_temp && temporal_reprojection_ && !foveated_grid_)
            use_temp = estimate_shift_data(prev_proxy_ptr, base_proxy_ptr, dx, dy, true);
        if (dx || dy)
            decode_history<true>(src_npu_u16, add_proxy_ptr, base_proxy_ptr, prev_proxy_ptr,
                                 prev_edit_ptr, dst_edit_ptr, use_temp, max_alpha, dx, dy, pool, dst_fp16_rgba);
        else
            decode_history<false>(src_npu_u16, add_proxy_ptr, base_proxy_ptr, prev_proxy_ptr,
                                  prev_edit_ptr, dst_edit_ptr, use_temp, max_alpha, 0, 0, pool, dst_fp16_rgba);
    }

    template<bool Warp>
    void decode_history(const uint16_t* src_npu_u16,
                        const float* add_proxy_ptr,
                        const float* base_proxy_ptr,
                        const float* prev_proxy_ptr,
                        const float* prev_edit_ptr,
                        float* dst_edit_ptr,
                        bool use_temp,
                        float max_alpha, int dx, int dy,
                        returnal_fast::ThreadPool& pool,
                        __fp16* dst_fp16_rgba = nullptr) const {
#ifdef HEXEN_FIDELITY
        trace_alpha.assign(size_t(grid_h_)*grid_w_,0.f);
        trace_history=use_temp;
#endif
        if (!uses_white_point_decode()) {
            decode_history_impl<Warp, 0>(src_npu_u16, add_proxy_ptr, base_proxy_ptr, prev_proxy_ptr,
                                         prev_edit_ptr, dst_edit_ptr, use_temp, max_alpha, dx, dy, pool, dst_fp16_rgba);
        } else if (!legacy_bright_) {
            decode_history_impl<Warp, 1>(src_npu_u16, add_proxy_ptr, base_proxy_ptr, prev_proxy_ptr,
                                         prev_edit_ptr, dst_edit_ptr, use_temp, max_alpha, dx, dy, pool, dst_fp16_rgba);
        } else if (white_point_scale_ > 1.001f) {
            decode_history_impl<Warp, 3>(src_npu_u16, add_proxy_ptr, base_proxy_ptr, prev_proxy_ptr,
                                         prev_edit_ptr, dst_edit_ptr, use_temp, max_alpha, dx, dy, pool, dst_fp16_rgba);
        } else {
            decode_history_impl<Warp, 2>(src_npu_u16, add_proxy_ptr, base_proxy_ptr, prev_proxy_ptr,
                                         prev_edit_ptr, dst_edit_ptr, use_temp, max_alpha, dx, dy, pool, dst_fp16_rgba);
        }
    }

    template<bool Warp, int WpMode>
    void decode_history_impl(const uint16_t* src_npu_u16,
                             const float* add_proxy_ptr,
                             const float* base_proxy_ptr,
                             const float* prev_proxy_ptr,
                             const float* prev_edit_ptr,
                             float* dst_edit_ptr,
                             bool use_temp,
                             float max_alpha, int dx, int dy,
                             returnal_fast::ThreadPool& pool,
                             __fp16* dst_fp16_rgba = nullptr) const {
        const float sc = W_.out_scale;
        const float sc025 = 0.25f * sc;
        const float zp = float(W_.out_zp);
        const float wp = white_point_scale_;
        const float inv_wp = 1.0f / wp;
        const float wp_g = std::max(1.0f, white_point_boost_);
        const float inv_wp_g = 1.0f / wp_g;
        const float wp_knee = white_point_knee_;
        const bool do_sig_skip = temporal_sigmoid_skip_;
        pool.parallel_for([&](int band, int bands) {
            const int r0 = (grid_h_ * band) / bands;
            const int r1 = (grid_h_ * (band + 1)) / bands;
            const float32x4_t v_zp = vdupq_n_f32(zp);
            const float32x4_t v_sc025 = vdupq_n_f32(sc025);
            const float32x4_t v_sc = vdupq_n_f32(sc);
            const float32x4_t v_wp = vdupq_n_f32(wp);
            const float32x4_t v_inv_wp = vdupq_n_f32(inv_wp);
            const float32x4_t v_wp_g = vdupq_n_f32(wp_g);
            const float32x4_t v_inv_wp_g = vdupq_n_f32(inv_wp_g);
            const float32x4_t v_wp_knee = vdupq_n_f32(wp_knee);
            const float32x4_t v_zero = vdupq_n_f32(0.0f);
            const float16x4_t v_zero_h = vdup_n_f16((__fp16)0.0f);
            const float32x4_t v_one = vdupq_n_f32(1.0f);
            const float32x4_t v_35 = vdupq_n_f32(35.0f);
            const float32x4_t v_90 = vdupq_n_f32(90.0f);
            const float32x4_t v_085 = vdupq_n_f32(0.85f);
            const float32x4_t v_maxa = vdupq_n_f32(max_alpha);
            const float32x4_t v_half = vdupq_n_f32(0.50f);
            uint64_t band_elig = 0;
            uint64_t band_tot = 0;

            for (int r = r0; r < r1; ++r) {
                const uint16_t* qrow = src_npu_u16 + (size_t(r) * field_w_) * 4;
                const float* padd = add_proxy_ptr + (size_t(r) * grid_w_) * 3;
                const float* pbas = base_proxy_ptr + (size_t(r) * grid_w_) * 3;
                const int sy = Warp ? r - dy : r;
                const bool valid_row = use_temp && (!Warp || (sy >= 0 && sy < grid_h_));
                const size_t prev_offset = valid_row ? size_t(sy) * grid_w_ * 3 : 0;
                const float* pprx = prev_proxy_ptr + prev_offset;
                const float* ped = prev_edit_ptr + prev_offset;
                float* ed = dst_edit_ptr + (size_t(r) * grid_w_) * 3;
                __fp16* fp16_row = dst_fp16_rgba ? (dst_fp16_rgba + (size_t(r) * size_t(grid_w_)) * 4) : nullptr;
                int c = 0;
                for (; c + 8 <= grid_w_; c += 8) {
                    uint16x8x4_t q4 = vld4q_u16(qrow + c * 4);
                    auto deq4 = [&](uint16x4_t u4, float32x4_t scale_v) {
                        return vmulq_f32(vsubq_f32(vcvtq_f32_u32(vmovl_u16(u4)), v_zp), scale_v);
                    };
                    auto proc4 = [&](int off, uint16x4_t q0, uint16x4_t q1, uint16x4_t q2, uint16x4_t q3) {
                        float32x4x3_t pa = vld3q_f32(padd + (c + off) * 3);
                        float32x4x3_t pb = (add_proxy_ptr == base_proxy_ptr) ? pa : vld3q_f32(pbas + (c + off) * 3);
                        float32x4_t er, eg, eb;
                        if constexpr (WpMode == 1) {
                            white_point_edit_rgb3_f32(pa, pb, deq4(q0, v_sc025), deq4(q1, v_sc025), deq4(q2, v_sc025),
                                                      v_wp, v_inv_wp, v_wp_g, v_inv_wp_g, v_wp_knee, er, eg, eb);
                        } else if constexpr (WpMode == 2 || WpMode == 3) {
                            white_point_edit_legacy_rgb3_f32<WpMode == 3>(pa, pb, deq4(q0, v_sc025), deq4(q1, v_sc025), deq4(q2, v_sc025),
                                                                          v_wp, v_inv_wp, er, eg, eb);
                        } else {
                            er = vsubq_f32(vminq_f32(vmaxq_f32(vaddq_f32(pa.val[0], deq4(q0, v_sc025)), v_zero), v_one), pb.val[0]);
                            eg = vsubq_f32(vminq_f32(vmaxq_f32(vaddq_f32(pa.val[1], deq4(q1, v_sc025)), v_zero), v_one), pb.val[1]);
                            eb = vsubq_f32(vminq_f32(vmaxq_f32(vaddq_f32(pa.val[2], deq4(q2, v_sc025)), v_zero), v_one), pb.val[2]);
                        }
                        const int sx = Warp ? c + off - dx : c + off;
                        if (valid_row && (!Warp || (sx > -4 && sx < grid_w_))) {
                            float32x4x3_t pp, pe;
                            const bool partial = Warp && (sx < 0 || sx+4 > grid_w_);
                            if (partial) {
                                // A pan can expose only part of a SIMD group. Stage
                                // the overlap without touching a neighboring row.
                                alignas(16) float rgb[12]{}, edit[12]{};
                                const int begin=std::max(0,-sx), end=std::min(4,grid_w_-sx);
                                const size_t bytes=size_t(end-begin)*3*sizeof(float);
                                std::memcpy(rgb+begin*3,pprx+(sx+begin)*3,bytes);
                                std::memcpy(edit+begin*3,ped+(sx+begin)*3,bytes);
                                pp=vld3q_f32(rgb);
                                pe=vld3q_f32(edit);
                            } else {
                                pp=vld3q_f32(pprx + sx * 3);
                                pe=vld3q_f32(ped + sx * 3);
                            }
                            float32x4_t md = vaddq_f32(vaddq_f32(vabdq_f32(pb.val[0], pp.val[0]),
                                                                 vabdq_f32(pb.val[1], pp.val[1])),
                                                       vabdq_f32(pb.val[2], pp.val[2]));
                            float32x4_t gate = vminq_f32(vmaxq_f32(vfmsq_f32(v_one, md, v_35), v_zero), v_one);
                            float32x4_t gate_still = vminq_f32(vmaxq_f32(vfmsq_f32(v_one, md, v_90), v_zero), v_one);
                            float32x4_t a_still = vmulq_f32(v_085, vmulq_f32(gate_still, gate_still));
                            const uint32x4_t det = vorrq_u32(vceqq_f32(gate, v_zero), vcgeq_f32(a_still, v_half));
                            const bool all_det = (vminvq_u32(det) != 0u);
                            ++band_tot;
                            if (all_det) ++band_elig;
                            float32x4_t a;
                            if (do_sig_skip && all_det) {
                                a = a_still;
                            } else {
                                float32x4_t sig_a = fast_sigmoid_f32(deq4(q3, v_sc));
                                a = vminq_f32(vmaxq_f32(vmulq_f32(vmulq_f32(v_maxa, sig_a), gate), v_zero), v_half);
                                a = vmaxq_f32(a, a_still);
                            }
                            if (partial) {
                                const int32x4_t ix={sx,sx+1,sx+2,sx+3};
                                // Negative indices also fail the unsigned comparison.
                                a=vbslq_f32(vcltq_u32(vreinterpretq_u32_s32(ix),vdupq_n_u32(grid_w_)),a,v_zero);
                            }
#ifdef HEXEN_FIDELITY
                            vst1q_f32(trace_alpha.data()+size_t(r)*grid_w_+c+off,a);
#endif
                            er = vfmaq_f32(er, vsubq_f32(pe.val[0], er), a);
                            eg = vfmaq_f32(eg, vsubq_f32(pe.val[1], eg), a);
                            eb = vfmaq_f32(eb, vsubq_f32(pe.val[2], eb), a);
                        }
                        float32x4x3_t out_v = {{er, eg, eb}};
                        vst3q_f32(ed + (c + off) * 3, out_v);
                        if (fp16_row) {
                            float16x4x4_t fout;
                            fout.val[0] = vcvt_f16_f32(er);
                            fout.val[1] = vcvt_f16_f32(eg);
                            fout.val[2] = vcvt_f16_f32(eb);
                            fout.val[3] = v_zero_h;
                            vst4_f16(fp16_row + (c + off) * 4, fout);
                        }
                    };
                    proc4(0, vget_low_u16(q4.val[0]), vget_low_u16(q4.val[1]), vget_low_u16(q4.val[2]), vget_low_u16(q4.val[3]));
                    proc4(4, vget_high_u16(q4.val[0]), vget_high_u16(q4.val[1]), vget_high_u16(q4.val[2]), vget_high_u16(q4.val[3]));
                }
                for (; c < grid_w_; ++c) {
                    const float h0 = (float(qrow[c * 4 + 0]) - zp) * sc025;
                    const float h1 = (float(qrow[c * 4 + 1]) - zp) * sc025;
                    const float h2 = (float(qrow[c * 4 + 2]) - zp) * sc025;
                    const float h3 = (float(qrow[c * 4 + 3]) - zp) * sc;
                    const float p0r = pbas[c * 3 + 0], p0g = pbas[c * 3 + 1], p0b = pbas[c * 3 + 2];
                    float er, eg, eb;
                    if constexpr (WpMode == 1) {
                        er = white_point_edit_scalar(padd[c * 3 + 0], p0r, h0, wp, inv_wp, wp_g, wp_knee);
                        eg = white_point_edit_scalar(padd[c * 3 + 1], p0g, h1, wp, inv_wp, wp_g, wp_knee);
                        eb = white_point_edit_scalar(padd[c * 3 + 2], p0b, h2, wp, inv_wp, wp_g, wp_knee);
                    } else if constexpr (WpMode == 2 || WpMode == 3) {
                        er = white_point_edit_legacy_scalar(padd[c * 3 + 0], p0r, h0, wp, inv_wp);
                        eg = white_point_edit_legacy_scalar(padd[c * 3 + 1], p0g, h1, wp, inv_wp);
                        eb = white_point_edit_legacy_scalar(padd[c * 3 + 2], p0b, h2, wp, inv_wp);
                    } else {
                        er = std::clamp(padd[c * 3 + 0] + h0, 0.0f, 1.0f) - p0r;
                        eg = std::clamp(padd[c * 3 + 1] + h1, 0.0f, 1.0f) - p0g;
                        eb = std::clamp(padd[c * 3 + 2] + h2, 0.0f, 1.0f) - p0b;
                    }
                    const int sx = Warp ? c - dx : c;
                    if (valid_row && (!Warp || (sx >= 0 && sx < grid_w_))) {
                        const float md = std::fabs(p0r - pprx[sx * 3 + 0]) + std::fabs(p0g - pprx[sx * 3 + 1]) + std::fabs(p0b - pprx[sx * 3 + 2]);
                        const float gate = std::clamp(1.0f - md * 35.0f, 0.0f, 1.0f);
                        const float gate_still = std::clamp(1.0f - md * 90.0f, 0.0f, 1.0f);
                        const float sig_a = 1.0f / (1.0f + std::exp(-std::clamp(h3, -16.0f, 16.0f)));
                        const float a_base = std::clamp(max_alpha * sig_a * gate, 0.0f, 0.50f);
                        const float a = std::max(a_base, 0.85f * gate_still * gate_still);
                        er = er * (1.0f - a) + ped[sx * 3 + 0] * a;
                        eg = eg * (1.0f - a) + ped[sx * 3 + 1] * a;
                        eb = eb * (1.0f - a) + ped[sx * 3 + 2] * a;
                    }
                    ed[c * 3 + 0] = er; ed[c * 3 + 1] = eg; ed[c * 3 + 2] = eb;
                    if (fp16_row) {
                        __fp16* fdst = fp16_row + c * 4;
                        fdst[0] = (__fp16)er;
                        fdst[1] = (__fp16)eg;
                        fdst[2] = (__fp16)eb;
                        fdst[3] = (__fp16)0.0f;
                    }
                }
            }
            if (band_tot > 0) {
                sig_skip_eligible_groups_.fetch_add(band_elig, std::memory_order_relaxed);
                sig_skip_total_groups_.fetch_add(band_tot, std::memory_order_relaxed);
            }
        });
    }

    struct Blk32W {
        alignas(64) __fp16 w1[32 * 128];
        alignas(64) __fp16 w2[128 * 32];
        alignas(64) __fp16 ffn_scale[32];
        alignas(64) __fp16 qkv[32 * 96];
        alignas(64) __fp16 prior[64 * 64];
        float temp;
        alignas(64) __fp16 proj[32 * 32];
        alignas(64) __fp16 attn_scale[32];
    };

    struct CpuWeights {
        float in_scale = 1.f;
        int32_t in_zp = 0;
        float out_scale = 1.f;
        int32_t out_zp = 0;
        alignas(64) __fp16 lift[16 * 32];
        Blk32W b00, b01, b02, b28, b29, b30;
        alignas(64) __fp16 down0[32 * 64];
        alignas(64) __fp16 up28[64 * 32];
        alignas(64) __fp16 up28_sc[32];
        alignas(64) __fp16 up30_ad[32];
        alignas(64) __fp16 up30_in[32];
        float head[32 * 4];
    };

    struct ThreadScratch {
        alignas(64) __fp16 x[64 * 32];
        alignas(64) __fp16 hid[64 * 128];
        alignas(64) __fp16 y[64 * 32];
        alignas(64) __fp16 qkv[64 * 96];
        alignas(64) __fp16 q[64 * 32];
        alignas(64) __fp16 kt[32 * 64];
        alignas(64) __fp16 v[64 * 32];
        alignas(64) __fp16 sc[64 * 64];
        alignas(64) __fp16 att[64 * 32];
    };

    static inline uint8_t add_edit_scalar(float src, float delta) {
        const int iv = int(src) + int(std::nearbyint(delta));
        return uint8_t(iv < 0 ? 0 : (iv > 255 ? 255 : iv));
    }

    static void init_axis(int grid_n, int dst_n, float off, float fit,
                          std::vector<int>& lo, std::vector<int>& hi, std::vector<float>& frac) {
        lo.resize(dst_n); hi.resize(dst_n); frac.resize(dst_n);
        for (int i = 0; i < dst_n; ++i) {
            const float g = off + (float(i) + 0.5f) * (fit / float(dst_n)) - 0.5f;
            const float gc = std::clamp(g, 0.0f, float(grid_n - 1));
            const int l = int(std::floor(gc));
            lo[i] = l;
            hi[i] = std::min(grid_n - 1, l + 1);
            frac[i] = gc - float(l);
        }
    }

    static inline uint32_t pcg_hash(uint32_t v) {
        v = (v >> ((v >> 28) + 4u)) ^ v;
        return v * 0x108EF2D9u;
    }
    static inline float pcg_u(uint32_t h, uint32_t a, uint32_t b) {
        uint32_t t = pcg_hash(h * a + b);
        return float(((t >> 30) ^ (t >> 8)) + 1u) * (1.0f / 16777216.0f);
    }
    static std::vector<__fp16> precompute_noise(int fh, int fw, uint32_t seed) {
        std::vector<__fp16> noise(size_t(fh) * fw * 3);
        constexpr float TWO_PI = 6.28318530717958647692f;
        for (uint32_t y = 0; y < uint32_t(fh); ++y) {
            for (uint32_t x = 0; x < uint32_t(fw); ++x) {
                uint32_t base = (x * 0x8DA6B343u) ^ (seed * 0x9E3779B9u) ^ (y * 0xD8163841u) ^ 0x243F6A88u;
                uint32_t t = pcg_hash(base);
                uint32_t h = (t >> 22) ^ t;
                float a = pcg_u(h, 0x2C9277B5u, 0xAC564B05u);
                float b = pcg_u(h, 0xFA6DC5F9u, 0x4712A88Eu) * TWO_PI;
                float c = pcg_u(h, 0xCAA5B80Du, 0x21DD796Bu);
                float d = pcg_u(h, 0x83232C31u, 0x3463E0ACu) * TWO_PI;
                float ra = std::sqrt(-2.0f * std::log(a));
                float rc = std::sqrt(-2.0f * std::log(c));
                size_t idx = (size_t(y) * fw + x) * 3;
                noise[idx + 0] = (__fp16)(ra * std::cos(b));
                noise[idx + 1] = (__fp16)(ra * std::sin(b));
                noise[idx + 2] = (__fp16)(rc * std::cos(d));
            }
        }
        return noise;
    }

    static inline int reflect_index(int p, int valid) {
        if (p >= valid) p = 2 * valid - p - 2;
        p = p % (2 * valid);
        if (p < 0) p += 2 * valid;
        return (p < valid) ? p : (2 * valid - 1 - p);
    }

    static inline void gemm_fp16_4x32(const __fp16* __restrict__ A,
                                      const __fp16* __restrict__ B,
                                      __fp16* __restrict__ C,
                                      int M, int K, int N,
                                      const __fp16* __restrict__ seed = nullptr) {
        for (int m = 0; m < M; m += 4) {
            const __fp16* a0 = A + (m + 0) * K;
            const __fp16* a1 = A + (m + 1) * K;
            const __fp16* a2 = A + (m + 2) * K;
            const __fp16* a3 = A + (m + 3) * K;
            for (int n = 0; n < N; n += 32) {
                float16x8_t c00, c01, c02, c03, c10, c11, c12, c13;
                float16x8_t c20, c21, c22, c23, c30, c31, c32, c33;
                if (seed) {
                    const __fp16* s0 = seed + (m + 0) * N + n;
                    const __fp16* s1 = seed + (m + 1) * N + n;
                    const __fp16* s2 = seed + (m + 2) * N + n;
                    const __fp16* s3 = seed + (m + 3) * N + n;
                    c00 = vld1q_f16(s0 + 0); c01 = vld1q_f16(s0 + 8); c02 = vld1q_f16(s0 + 16); c03 = vld1q_f16(s0 + 24);
                    c10 = vld1q_f16(s1 + 0); c11 = vld1q_f16(s1 + 8); c12 = vld1q_f16(s1 + 16); c13 = vld1q_f16(s1 + 24);
                    c20 = vld1q_f16(s2 + 0); c21 = vld1q_f16(s2 + 8); c22 = vld1q_f16(s2 + 16); c23 = vld1q_f16(s2 + 24);
                    c30 = vld1q_f16(s3 + 0); c31 = vld1q_f16(s3 + 8); c32 = vld1q_f16(s3 + 16); c33 = vld1q_f16(s3 + 24);
                } else {
                    c00 = c01 = c02 = c03 = vdupq_n_f16(0);
                    c10 = c11 = c12 = c13 = vdupq_n_f16(0);
                    c20 = c21 = c22 = c23 = vdupq_n_f16(0);
                    c30 = c31 = c32 = c33 = vdupq_n_f16(0);
                }
                for (int k = 0; k < K; k += 8) {
                    float16x8_t va0 = vld1q_f16(a0 + k);
                    float16x8_t va1 = vld1q_f16(a1 + k);
                    float16x8_t va2 = vld1q_f16(a2 + k);
                    float16x8_t va3 = vld1q_f16(a3 + k);
                    #define T2_STEP(LANE) do { \
                        const __fp16* bk = B + (k + LANE) * N + n; \
                        float16x8_t b0 = vld1q_f16(bk + 0), b1 = vld1q_f16(bk + 8), b2 = vld1q_f16(bk + 16), b3 = vld1q_f16(bk + 24); \
                        c00 = vfmaq_laneq_f16(c00, b0, va0, LANE); c01 = vfmaq_laneq_f16(c01, b1, va0, LANE); \
                        c02 = vfmaq_laneq_f16(c02, b2, va0, LANE); c03 = vfmaq_laneq_f16(c03, b3, va0, LANE); \
                        c10 = vfmaq_laneq_f16(c10, b0, va1, LANE); c11 = vfmaq_laneq_f16(c11, b1, va1, LANE); \
                        c12 = vfmaq_laneq_f16(c12, b2, va1, LANE); c13 = vfmaq_laneq_f16(c13, b3, va1, LANE); \
                        c20 = vfmaq_laneq_f16(c20, b0, va2, LANE); c21 = vfmaq_laneq_f16(c21, b1, va2, LANE); \
                        c22 = vfmaq_laneq_f16(c22, b2, va2, LANE); c23 = vfmaq_laneq_f16(c23, b3, va2, LANE); \
                        c30 = vfmaq_laneq_f16(c30, b0, va3, LANE); c31 = vfmaq_laneq_f16(c31, b1, va3, LANE); \
                        c32 = vfmaq_laneq_f16(c32, b2, va3, LANE); c33 = vfmaq_laneq_f16(c33, b3, va3, LANE); \
                    } while (0)
                    T2_STEP(0); T2_STEP(1); T2_STEP(2); T2_STEP(3);
                    T2_STEP(4); T2_STEP(5); T2_STEP(6); T2_STEP(7);
                    #undef T2_STEP
                }
                __fp16* d0 = C + (m + 0) * N + n;
                __fp16* d1 = C + (m + 1) * N + n;
                __fp16* d2 = C + (m + 2) * N + n;
                __fp16* d3 = C + (m + 3) * N + n;
                vst1q_f16(d0 + 0, c00); vst1q_f16(d0 + 8, c01); vst1q_f16(d0 + 16, c02); vst1q_f16(d0 + 24, c03);
                vst1q_f16(d1 + 0, c10); vst1q_f16(d1 + 8, c11); vst1q_f16(d1 + 16, c12); vst1q_f16(d1 + 24, c13);
                vst1q_f16(d2 + 0, c20); vst1q_f16(d2 + 8, c21); vst1q_f16(d2 + 16, c22); vst1q_f16(d2 + 24, c23);
                vst1q_f16(d3 + 0, c30); vst1q_f16(d3 + 8, c31); vst1q_f16(d3 + 16, c32); vst1q_f16(d3 + 24, c33);
            }
        }
    }

    static inline void cubic_silu_fp16(__fp16* p, int count) {
        float16x8_t v_m4 = vdupq_n_f16((__fp16)-4.0f), v_p4 = vdupq_n_f16((__fp16)4.0f);
        float16x8_t v_c1 = vdupq_n_f16((__fp16)-0.055908203125f);
        float16x8_t v_c2 = vdupq_n_f16((__fp16)0.447265625f);
        float16x8_t v_c3 = vdupq_n_f16((__fp16)0.89453125f);
        for (int i = 0; i < count; i += 8) {
            float16x8_t v = vld1q_f16(p + i);
            float16x8_t b = vminq_f16(vmaxq_f16(v, v_m4), v_p4);
            float16x8_t q = vfmaq_f16(v_c2, vabsq_f16(b), v_c1);
            q = vfmaq_f16(v_c3, b, q);
            vst1q_f16(p + i, vmulq_f16(v, q));
        }
    }

    // Native DLSS 5 window-attention exponential bit-trick (open-dlss/docs/network.md):
    // 4 ARM64 NEON FP16 instructions per 8 elements — zero max pass, zero FP32 transcendental exp!
    static inline void softmax64_fp16(__fp16* scores) {
        const float16x8_t va = vdupq_n_f16((__fp16)0.044921875f);
        const float16x8_t vb = vdupq_n_f16((__fp16)1.30078125f);
        const float16x8_t vlo = vdupq_n_f16((__fp16)1.03125f);
        const float16x8_t vhi = vdupq_n_f16((__fp16)1.5693359375f);
        const uint16x8_t vxor = vdupq_n_u16(0x8000u);
        for (int t = 0; t < 64; ++t) {
            __fp16* sr = scores + t * 64;
            float16x8_t e0, e1, e2, e3, e4, e5, e6, e7;
            auto exp8 = [&](int off) -> float16x8_t {
                float16x8_t x = vminq_f16(vmaxq_f16(vfmaq_f16(vb, vld1q_f16(sr + off), va), vlo), vhi);
                return vreinterpretq_f16_u16(veorq_u16(vshlq_n_u16(vreinterpretq_u16_f16(x), 5), vxor));
            };
            e0 = exp8(0);  e1 = exp8(8);  e2 = exp8(16); e3 = exp8(24);
            e4 = exp8(32); e5 = exp8(40); e6 = exp8(48); e7 = exp8(56);
            float16x8_t s01 = vaddq_f16(vaddq_f16(e0, e1), vaddq_f16(e2, e3));
            float16x8_t s45 = vaddq_f16(vaddq_f16(e4, e5), vaddq_f16(e6, e7));
            float16x8_t vsum = vaddq_f16(s01, s45);
            float32x4_t s32 = vaddq_f32(vcvt_f32_f16(vget_low_f16(vsum)), vcvt_f32_f16(vget_high_f16(vsum)));
            float16x8_t vinv = vdupq_n_f16((__fp16)(1.0f / vaddvq_f32(s32)));
            vst1q_f16(sr + 0,  vmulq_f16(e0, vinv)); vst1q_f16(sr + 8,  vmulq_f16(e1, vinv));
            vst1q_f16(sr + 16, vmulq_f16(e2, vinv)); vst1q_f16(sr + 24, vmulq_f16(e3, vinv));
            vst1q_f16(sr + 32, vmulq_f16(e4, vinv)); vst1q_f16(sr + 40, vmulq_f16(e5, vinv));
            vst1q_f16(sr + 48, vmulq_f16(e6, vinv)); vst1q_f16(sr + 56, vmulq_f16(e7, vinv));
        }
    }

    // ARM64 NEON 8x8 FP16 transpose (src[8 rows, stride src_stride] -> dst[8 cols, stride dst_stride])
    static inline void transpose_8x8_f16(const __fp16* __restrict__ src, int src_stride,
                                         __fp16* __restrict__ dst, int dst_stride) {
        float16x8_t r0 = vld1q_f16(src + 0 * src_stride);
        float16x8_t r1 = vld1q_f16(src + 1 * src_stride);
        float16x8_t r2 = vld1q_f16(src + 2 * src_stride);
        float16x8_t r3 = vld1q_f16(src + 3 * src_stride);
        float16x8_t r4 = vld1q_f16(src + 4 * src_stride);
        float16x8_t r5 = vld1q_f16(src + 5 * src_stride);
        float16x8_t r6 = vld1q_f16(src + 6 * src_stride);
        float16x8_t r7 = vld1q_f16(src + 7 * src_stride);
        // Stage 1: 16-bit pairs
        float16x8_t t0 = vtrn1q_f16(r0, r1), t1 = vtrn2q_f16(r0, r1);
        float16x8_t t2 = vtrn1q_f16(r2, r3), t3 = vtrn2q_f16(r2, r3);
        float16x8_t t4 = vtrn1q_f16(r4, r5), t5 = vtrn2q_f16(r4, r5);
        float16x8_t t6 = vtrn1q_f16(r6, r7), t7 = vtrn2q_f16(r6, r7);
        // Stage 2: 32-bit pairs
        uint32x4_t u0 = vtrn1q_u32(vreinterpretq_u32_f16(t0), vreinterpretq_u32_f16(t2));
        uint32x4_t u2 = vtrn2q_u32(vreinterpretq_u32_f16(t0), vreinterpretq_u32_f16(t2));
        uint32x4_t u1 = vtrn1q_u32(vreinterpretq_u32_f16(t1), vreinterpretq_u32_f16(t3));
        uint32x4_t u3 = vtrn2q_u32(vreinterpretq_u32_f16(t1), vreinterpretq_u32_f16(t3));
        uint32x4_t u4 = vtrn1q_u32(vreinterpretq_u32_f16(t4), vreinterpretq_u32_f16(t6));
        uint32x4_t u6 = vtrn2q_u32(vreinterpretq_u32_f16(t4), vreinterpretq_u32_f16(t6));
        uint32x4_t u5 = vtrn1q_u32(vreinterpretq_u32_f16(t5), vreinterpretq_u32_f16(t7));
        uint32x4_t u7 = vtrn2q_u32(vreinterpretq_u32_f16(t5), vreinterpretq_u32_f16(t7));
        // Stage 3: 64-bit pairs
        auto store_pair = [&](uint32x4_t a, uint32x4_t b, int row_lo, int row_hi) {
            uint64x2_t p0 = vtrn1q_u64(vreinterpretq_u64_u32(a), vreinterpretq_u64_u32(b));
            uint64x2_t p1 = vtrn2q_u64(vreinterpretq_u64_u32(a), vreinterpretq_u64_u32(b));
            vst1q_f16(dst + row_lo * dst_stride, vreinterpretq_f16_u64(p0));
            vst1q_f16(dst + row_hi * dst_stride, vreinterpretq_f16_u64(p1));
        };
        store_pair(u0, u4, 0, 4);
        store_pair(u1, u5, 1, 5);
        store_pair(u2, u6, 2, 6);
        store_pair(u3, u7, 3, 7);
    }

    static inline float rsqrt_f32(float x) {
        float32x2_t v = vdup_n_f32(std::max(x, 1e-12f));
        float32x2_t e = vrsqrte_f32(v);
        e = vmul_f32(e, vrsqrts_f32(vmul_f32(v, e), e));
        return vget_lane_f32(e, 0);
    }

    void ensure_scratches(int n) {
        if (int(scratches_.size()) < n) scratches_.resize(size_t(n));
    }

    void run_blk32_ph0(returnal_fast::ThreadPool& pool,
                       const __fp16* x_in, const float* proxy_rgb,
                       const float* prev_neu, const float* prev_prx,
                       const __fp16* noise_buf, const __fp16* lift_w,
                       __fp16* out_full, __fp16* out_pool2,
                       const Blk32W& W, int H, int W_PX) {
        const int NW = W_PX / 8;
        const int N_WIN = (H / 8) * NW;
        std::atomic<int> next_w{0};
        pool.parallel_for([&](int tid, int) {
            ThreadScratch* S = &scratches_[size_t(tid)];
            float16x8_t fsc0 = vld1q_f16(W.ffn_scale + 0), fsc1 = vld1q_f16(W.ffn_scale + 8);
            float16x8_t fsc2 = vld1q_f16(W.ffn_scale + 16), fsc3 = vld1q_f16(W.ffn_scale + 24);
            float16x8_t asc0 = vld1q_f16(W.attn_scale + 0), asc1 = vld1q_f16(W.attn_scale + 8);
            float16x8_t asc2 = vld1q_f16(W.attn_scale + 16), asc3 = vld1q_f16(W.attn_scale + 24);
            float16x8_t v_qtr = vdupq_n_f16((__fp16)0.25f);
            for (;;) {
                const int w0 = next_w.fetch_add(16, std::memory_order_relaxed);
                if (w0 >= N_WIN) break;
                const int w1 = std::min(N_WIN, w0 + 16);
                for (int wi = w0; wi < w1; ++wi) {
                    const int wy = wi / NW, wx = wi % NW;
                    const int y0 = wy * 8, x0 = wx * 8;
                    if (proxy_rgb) {
                        alignas(64) __fp16 f16[64 * 16];
                        for (int r = 0; r < 8; ++r) {
                            const int ry = reflect_index(y0 + r, grid_h_);
                            for (int c = 0; c < 8; ++c) {
                                const int rx = reflect_index(x0 + c, grid_w_);
                                const int t = r * 8 + c;
                                __fp16* fp = f16 + t * 16;
                                const __fp16* np = noise_buf + (size_t(y0 + r) * W_PX + (x0 + c)) * 3;
                                const size_t pix_off = (size_t(ry) * grid_w_ + rx) * 3;
                                const float* rp = proxy_rgb + pix_off;
                                fp[0] = np[0]; fp[1] = np[1]; fp[2] = np[2];
                                fp[3] = (__fp16)1.0f;
                                const __fp16 cr = (__fp16)((rp[0] - 0.5f) * 0.125f);
                                const __fp16 cg = (__fp16)((rp[1] - 0.5f) * 0.125f);
                                const __fp16 cb = (__fp16)((rp[2] - 0.5f) * 0.125f);
                                fp[4] = cr; fp[5] = cg; fp[6] = cb;
                                if (prev_neu) {
                                    const float* pp = prev_prx + pix_off;
                                    const float md = std::fabs(rp[0] - pp[0]) + std::fabs(rp[1] - pp[1]) + std::fabs(rp[2] - pp[2]);
                                    if (md < 0.08f) {
                                        const float* hn = prev_neu + pix_off;
                                        fp[7] = (__fp16)((hn[0] - 0.5f) * 0.125f);
                                        fp[8] = (__fp16)((hn[1] - 0.5f) * 0.125f);
                                        fp[9] = (__fp16)((hn[2] - 0.5f) * 0.125f);
                                    } else {
                                        fp[7] = cr; fp[8] = cg; fp[9] = cb;
                                    }
                                } else {
                                    fp[7] = cr; fp[8] = cg; fp[9] = cb;
                                }
                                fp[10] = (__fp16)0.0f;
                                fp[11] = (__fp16)1.0f; fp[12] = (__fp16)1.0f;
                                fp[13] = (__fp16)-1.0f; fp[14] = (__fp16)-1.0f;
                                fp[15] = (__fp16)0.0f;
                            }
                        }
                        gemm_fp16_4x32(f16, lift_w, S->x, 64, 16, 32);
                        for (int t = 0; t < 64; ++t) {
                            __fp16* xp = S->x + t * 32;
                            __fp16* sp = S->y + t * 32;
                            vst1q_f16(sp + 0,  vmulq_f16(vld1q_f16(xp + 0),  fsc0));
                            vst1q_f16(sp + 8,  vmulq_f16(vld1q_f16(xp + 8),  fsc1));
                            vst1q_f16(sp + 16, vmulq_f16(vld1q_f16(xp + 16), fsc2));
                            vst1q_f16(sp + 24, vmulq_f16(vld1q_f16(xp + 24), fsc3));
                        }
                    } else {
                        for (int r = 0; r < 8; ++r) {
                            const __fp16* sr = x_in + (size_t(y0 + r) * W_PX + x0) * 32;
                            __fp16* dx = S->x + (r * 8) * 32;
                            __fp16* ds = S->y + (r * 8) * 32;
                            for (int c = 0; c < 8; ++c) {
                                float16x8_t a0 = vld1q_f16(sr + c * 32 + 0),  a1 = vld1q_f16(sr + c * 32 + 8);
                                float16x8_t a2 = vld1q_f16(sr + c * 32 + 16), a3 = vld1q_f16(sr + c * 32 + 24);
                                vst1q_f16(dx + c * 32 + 0, a0);  vst1q_f16(dx + c * 32 + 8, a1);
                                vst1q_f16(dx + c * 32 + 16, a2); vst1q_f16(dx + c * 32 + 24, a3);
                                vst1q_f16(ds + c * 32 + 0, vmulq_f16(a0, fsc0));  vst1q_f16(ds + c * 32 + 8, vmulq_f16(a1, fsc1));
                                vst1q_f16(ds + c * 32 + 16, vmulq_f16(a2, fsc2)); vst1q_f16(ds + c * 32 + 24, vmulq_f16(a3, fsc3));
                            }
                        }
                    }

                    gemm_fp16_4x32(S->x, W.w1, S->hid, 64, 32, 128);
                    cubic_silu_fp16(S->hid, 64 * 128);
                    gemm_fp16_4x32(S->hid, W.w2, S->y, 64, 128, 32, S->y);
                    gemm_fp16_4x32(S->y, W.qkv, S->qkv, 64, 32, 96);

                    alignas(64) __fp16 kn_rows[64 * 32];
                    for (int t = 0; t < 64; ++t) {
                        const __fp16* row = S->qkv + t * 96;
                        float16x8_t q0 = vld1q_f16(row + 0),  q1 = vld1q_f16(row + 8),  q2 = vld1q_f16(row + 16), q3 = vld1q_f16(row + 24);
                        float16x8_t k0 = vld1q_f16(row + 32), k1 = vld1q_f16(row + 40), k2 = vld1q_f16(row + 48), k3 = vld1q_f16(row + 56);
                        float16x8_t qs = vfmaq_f16(vfmaq_f16(vfmaq_f16(vmulq_f16(q0, q0), q1, q1), q2, q2), q3, q3);
                        float16x8_t ks = vfmaq_f16(vfmaq_f16(vfmaq_f16(vmulq_f16(k0, k0), k1, k1), k2, k2), k3, k3);
                        float qnorm = vaddvq_f32(vaddq_f32(vcvt_f32_f16(vget_low_f16(qs)), vcvt_f32_f16(vget_high_f16(qs))));
                        float knorm = vaddvq_f32(vaddq_f32(vcvt_f32_f16(vget_low_f16(ks)), vcvt_f32_f16(vget_high_f16(ks))));
                        float16x8_t vqi = vdupq_n_f16((__fp16)(W.temp * rsqrt_f32(qnorm)));
                        float16x8_t vki = vdupq_n_f16((__fp16)(rsqrt_f32(knorm)));
                        vst1q_f16(S->q + t * 32 + 0,  vmulq_f16(q0, vqi));
                        vst1q_f16(S->q + t * 32 + 8,  vmulq_f16(q1, vqi));
                        vst1q_f16(S->q + t * 32 + 16, vmulq_f16(q2, vqi));
                        vst1q_f16(S->q + t * 32 + 24, vmulq_f16(q3, vqi));
                        vst1q_f16(kn_rows + t * 32 + 0,  vmulq_f16(k0, vki));
                        vst1q_f16(kn_rows + t * 32 + 8,  vmulq_f16(k1, vki));
                        vst1q_f16(kn_rows + t * 32 + 16, vmulq_f16(k2, vki));
                        vst1q_f16(kn_rows + t * 32 + 24, vmulq_f16(k3, vki));
                        std::memcpy(S->v + t * 32, row + 64, 32 * sizeof(__fp16));
                    }
                    // NEON 8x8 transpose: kn_rows[64, 32] -> S->kt[32, 64]
                    for (int tb = 0; tb < 64; tb += 8) {
                        for (int db = 0; db < 32; db += 8) {
                            transpose_8x8_f16(kn_rows + tb * 32 + db, 32, S->kt + db * 64 + tb, 64);
                        }
                    }

                    gemm_fp16_4x32(S->q, S->kt, S->sc, 64, 32, 64, W.prior);
                    softmax64_fp16(S->sc);
                    gemm_fp16_4x32(S->sc, S->v, S->att, 64, 64, 32);

                    for (int t = 0; t < 64; ++t) {
                        const __fp16* yr = S->y + t * 32;
                        __fp16* dr = S->x + t * 32;
                        vst1q_f16(dr + 0,  vmulq_f16(vld1q_f16(yr + 0),  asc0));
                        vst1q_f16(dr + 8,  vmulq_f16(vld1q_f16(yr + 8),  asc1));
                        vst1q_f16(dr + 16, vmulq_f16(vld1q_f16(yr + 16), asc2));
                        vst1q_f16(dr + 24, vmulq_f16(vld1q_f16(yr + 24), asc3));
                    }
                    gemm_fp16_4x32(S->att, W.proj, S->y, 64, 32, 32, S->x);

                    for (int r = 0; r < 8; ++r) {
                        std::memcpy(out_full + (size_t(y0 + r) * W_PX + x0) * 32, S->y + (r * 8) * 32, 8 * 32 * sizeof(__fp16));
                    }
                    if (out_pool2) {
                        for (int pr = 0; pr < 4; ++pr) {
                            __fp16* pd = out_pool2 + (size_t(wy * 4 + pr) * (W_PX / 2) + wx * 4) * 32;
                            for (int pc = 0; pc < 4; ++pc) {
                                const __fp16* p00 = S->y + ((pr * 2 + 0) * 8 + pc * 2 + 0) * 32;
                                const __fp16* p01 = S->y + ((pr * 2 + 0) * 8 + pc * 2 + 1) * 32;
                                const __fp16* p10 = S->y + ((pr * 2 + 1) * 8 + pc * 2 + 0) * 32;
                                const __fp16* p11 = S->y + ((pr * 2 + 1) * 8 + pc * 2 + 1) * 32;
                                for (int d = 0; d < 32; d += 8) {
                                    float16x8_t s = vaddq_f16(vaddq_f16(vld1q_f16(p00 + d), vld1q_f16(p01 + d)),
                                                              vaddq_f16(vld1q_f16(p10 + d), vld1q_f16(p11 + d)));
                                    vst1q_f16(pd + pc * 32 + d, vmulq_f16(s, v_qtr));
                                }
                            }
                        }
                    }
                }
            }
        });
    }

    void run_blk32_shifted(returnal_fast::ThreadPool& pool,
                           const __fp16* x_in, __fp16* out_full,
                           const Blk32W& W, int H, int W_PX, int sx, int sy) {
        const int n_chunks = (H * W_PX) / 64;
        std::atomic<int> next_c{0};
        pool.parallel_for([&](int tid, int) {
            ThreadScratch* S = &scratches_[size_t(tid)];
            float16x8_t fsc0 = vld1q_f16(W.ffn_scale + 0), fsc1 = vld1q_f16(W.ffn_scale + 8);
            float16x8_t fsc2 = vld1q_f16(W.ffn_scale + 16), fsc3 = vld1q_f16(W.ffn_scale + 24);
            for (;;) {
                const int c0 = next_c.fetch_add(16, std::memory_order_relaxed);
                if (c0 >= n_chunks) break;
                const int c1 = std::min(n_chunks, c0 + 16);
                for (int ci = c0; ci < c1; ++ci) {
                    const __fp16* xp = x_in + size_t(ci) * 64 * 32;
                    __fp16* yp = buf_y_.data() + size_t(ci) * 64 * 32;
                    __fp16* qp = buf_q_.data() + size_t(ci) * 64 * 32;
                    __fp16* kp = buf_k_.data() + size_t(ci) * 64 * 32;
                    __fp16* vp = buf_v_.data() + size_t(ci) * 64 * 32;
                    for (int t = 0; t < 64; ++t) {
                        const __fp16* r = xp + t * 32;
                        __fp16* s = S->y + t * 32;
                        vst1q_f16(s + 0,  vmulq_f16(vld1q_f16(r + 0),  fsc0));
                        vst1q_f16(s + 8,  vmulq_f16(vld1q_f16(r + 8),  fsc1));
                        vst1q_f16(s + 16, vmulq_f16(vld1q_f16(r + 16), fsc2));
                        vst1q_f16(s + 24, vmulq_f16(vld1q_f16(r + 24), fsc3));
                    }
                    gemm_fp16_4x32(xp, W.w1, S->hid, 64, 32, 128);
                    cubic_silu_fp16(S->hid, 64 * 128);
                    gemm_fp16_4x32(S->hid, W.w2, S->y, 64, 128, 32, S->y);
                    std::memcpy(yp, S->y, 64 * 32 * sizeof(__fp16));
                    gemm_fp16_4x32(S->y, W.qkv, S->qkv, 64, 32, 96);
                    for (int t = 0; t < 64; ++t) {
                        const __fp16* row = S->qkv + t * 96;
                        float16x8_t q0 = vld1q_f16(row + 0),  q1 = vld1q_f16(row + 8),  q2 = vld1q_f16(row + 16), q3 = vld1q_f16(row + 24);
                        float16x8_t k0 = vld1q_f16(row + 32), k1 = vld1q_f16(row + 40), k2 = vld1q_f16(row + 48), k3 = vld1q_f16(row + 56);
                        float16x8_t qs = vfmaq_f16(vfmaq_f16(vfmaq_f16(vmulq_f16(q0, q0), q1, q1), q2, q2), q3, q3);
                        float16x8_t ks = vfmaq_f16(vfmaq_f16(vfmaq_f16(vmulq_f16(k0, k0), k1, k1), k2, k2), k3, k3);
                        float qnorm = vaddvq_f32(vaddq_f32(vcvt_f32_f16(vget_low_f16(qs)), vcvt_f32_f16(vget_high_f16(qs))));
                        float knorm = vaddvq_f32(vaddq_f32(vcvt_f32_f16(vget_low_f16(ks)), vcvt_f32_f16(vget_high_f16(ks))));
                        float16x8_t vqi = vdupq_n_f16((__fp16)(W.temp * rsqrt_f32(qnorm)));
                        float16x8_t vki = vdupq_n_f16((__fp16)(rsqrt_f32(knorm)));
                        vst1q_f16(qp + t * 32 + 0,  vmulq_f16(q0, vqi));
                        vst1q_f16(qp + t * 32 + 8,  vmulq_f16(q1, vqi));
                        vst1q_f16(qp + t * 32 + 16, vmulq_f16(q2, vqi));
                        vst1q_f16(qp + t * 32 + 24, vmulq_f16(q3, vqi));
                        vst1q_f16(kp + t * 32 + 0,  vmulq_f16(k0, vki));
                        vst1q_f16(kp + t * 32 + 8,  vmulq_f16(k1, vki));
                        vst1q_f16(kp + t * 32 + 16, vmulq_f16(k2, vki));
                        vst1q_f16(kp + t * 32 + 24, vmulq_f16(k3, vki));
                        std::memcpy(vp + t * 32, row + 64, 32 * sizeof(__fp16));
                    }
                }
            }
        });

        const int nh = (H + sy + 7) / 8;
        const int nw = (W_PX + sx + 7) / 8;
        const int n_win = nh * nw;
        std::atomic<int> next_w{0};
        pool.parallel_for([&](int tid, int) {
            ThreadScratch* S = &scratches_[size_t(tid)];
            float16x8_t asc0 = vld1q_f16(W.attn_scale + 0), asc1 = vld1q_f16(W.attn_scale + 8);
            float16x8_t asc2 = vld1q_f16(W.attn_scale + 16), asc3 = vld1q_f16(W.attn_scale + 24);
            for (;;) {
                const int w0 = next_w.fetch_add(16, std::memory_order_relaxed);
                if (w0 >= n_win) break;
                const int w1 = std::min(n_win, w0 + 16);
                for (int wi = w0; wi < w1; ++wi) {
                    const int wy = wi / nw, wx = wi % nw;
                    const int y0 = wy * 8 - sy, x0 = wx * 8 - sx;
                    const bool interior = (y0 >= 0 && y0 + 8 <= H && x0 >= 0 && x0 + 8 <= W_PX);
                    if (interior) {
                        for (int r = 0; r < 8; ++r) {
                            const size_t base = (size_t(y0 + r) * W_PX + x0) * 32;
                            std::memcpy(S->q + (r * 8) * 32, buf_q_.data() + base, 8 * 32 * sizeof(__fp16));
                            std::memcpy(S->v + (r * 8) * 32, buf_v_.data() + base, 8 * 32 * sizeof(__fp16));
                            const __fp16* kr = buf_k_.data() + base;
                            for (int db = 0; db < 32; db += 8) {
                                transpose_8x8_f16(kr + db, 32, S->kt + db * 64 + r * 8, 64);
                            }
                            const __fp16* yr = buf_y_.data() + base;
                            __fp16* ds = S->x + (r * 8) * 32;
                            for (int c = 0; c < 8; ++c) {
                                vst1q_f16(ds + c * 32 + 0,  vmulq_f16(vld1q_f16(yr + c * 32 + 0),  asc0));
                                vst1q_f16(ds + c * 32 + 8,  vmulq_f16(vld1q_f16(yr + c * 32 + 8),  asc1));
                                vst1q_f16(ds + c * 32 + 16, vmulq_f16(vld1q_f16(yr + c * 32 + 16), asc2));
                                vst1q_f16(ds + c * 32 + 24, vmulq_f16(vld1q_f16(yr + c * 32 + 24), asc3));
                            }
                        }
                    } else {
                        std::memset(S->q, 0, sizeof(S->q));
                        std::memset(S->kt, 0, sizeof(S->kt));
                        std::memset(S->v, 0, sizeof(S->v));
                        std::memset(S->x, 0, sizeof(S->x));
                        for (int r = 0; r < 8; ++r) {
                            const int py = y0 + r;
                            if (py < 0 || py >= H) continue;
                            for (int c = 0; c < 8; ++c) {
                                const int px = x0 + c;
                                if (px < 0 || px >= W_PX) continue;
                                const int t = r * 8 + c;
                                const size_t off = (size_t(py) * W_PX + px) * 32;
                                std::memcpy(S->q + t * 32, buf_q_.data() + off, 32 * sizeof(__fp16));
                                std::memcpy(S->v + t * 32, buf_v_.data() + off, 32 * sizeof(__fp16));
                                for (int d = 0; d < 32; ++d) S->kt[d * 64 + t] = buf_k_[off + d];
                                const __fp16* yr = buf_y_.data() + off;
                                __fp16* ds = S->x + t * 32;
                                vst1q_f16(ds + 0,  vmulq_f16(vld1q_f16(yr + 0),  asc0));
                                vst1q_f16(ds + 8,  vmulq_f16(vld1q_f16(yr + 8),  asc1));
                                vst1q_f16(ds + 16, vmulq_f16(vld1q_f16(yr + 16), asc2));
                                vst1q_f16(ds + 24, vmulq_f16(vld1q_f16(yr + 24), asc3));
                            }
                        }
                    }

                    gemm_fp16_4x32(S->q, S->kt, S->sc, 64, 32, 64, W.prior);
                    softmax64_fp16(S->sc);
                    gemm_fp16_4x32(S->sc, S->v, S->att, 64, 64, 32);
                    gemm_fp16_4x32(S->att, W.proj, S->y, 64, 32, 32, S->x);

                    if (interior) {
                        for (int r = 0; r < 8; ++r) {
                            std::memcpy(out_full + (size_t(y0 + r) * W_PX + x0) * 32, S->y + (r * 8) * 32, 8 * 32 * sizeof(__fp16));
                        }
                    } else {
                        for (int r = 0; r < 8; ++r) {
                            const int py = y0 + r;
                            if (py < 0 || py >= H) continue;
                            for (int c = 0; c < 8; ++c) {
                                const int px = x0 + c;
                                if (px < 0 || px >= W_PX) continue;
                                std::memcpy(out_full + (size_t(py) * W_PX + px) * 32, S->y + (r * 8 + c) * 32, 32 * sizeof(__fp16));
                            }
                        }
                    }
                }
            }
        });
    }

    void load_weights(const std::string& path) {
        std::ifstream f(path, std::ios::binary);
        if (!f) throw std::runtime_error("Missing teacher CPU weights: " + path);
        char magic[8];
        f.read(magic, 8);
        if (std::memcmp(magic, "NRHYB001", 8) == 0) {
            is_pure_ = false;
            grid_w_ = 640; grid_h_ = 360; field_w_ = 640; field_h_ = 384; core_h_ = 96; core_w_ = 160;
        } else if (std::memcmp(magic, "NRHYB002", 8) == 0) {
            int32_t hdr[7];
            f.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
            is_pure_ = (hdr[0] != 0);
            grid_w_ = hdr[1]; grid_h_ = hdr[2];
            field_w_ = hdr[3]; field_h_ = hdr[4];
            core_h_ = hdr[5]; core_w_ = hdr[6];
        } else {
            throw std::runtime_error("Bad teacher weight pack magic");
        }
        f.read(reinterpret_cast<char*>(&W_.in_scale), 4);
        f.read(reinterpret_cast<char*>(&W_.in_zp), 4);
        f.read(reinterpret_cast<char*>(&W_.out_scale), 4);
        f.read(reinterpret_cast<char*>(&W_.out_zp), 4);

        auto read_f16 = [&](__fp16* dst, size_t n) {
            std::vector<float> tmp(n);
            f.read(reinterpret_cast<char*>(tmp.data()), n * 4);
            for (size_t i = 0; i < n; ++i) dst[i] = (__fp16)tmp[i];
        };
        auto read_blk = [&](Blk32W& b) {
            read_f16(b.w1, 32 * 128);
            read_f16(b.w2, 128 * 32);
            read_f16(b.ffn_scale, 32);
            read_f16(b.qkv, 32 * 96);
            read_f16(b.prior, 64 * 64);
            f.read(reinterpret_cast<char*>(&b.temp), 4);
            read_f16(b.proj, 32 * 32);
            read_f16(b.attn_scale, 32);
        };
        read_f16(W_.lift, 16 * 32);
        if (!is_pure_) {
            read_blk(W_.b00); read_blk(W_.b01); read_blk(W_.b02);
            read_blk(W_.b28); read_blk(W_.b29); read_blk(W_.b30);
            read_f16(W_.down0, 32 * 64);
            read_f16(W_.up28, 64 * 32);
            read_f16(W_.up28_sc, 32);
            read_f16(W_.up30_ad, 32);
            read_f16(W_.up30_in, 32);
            f.read(reinterpret_cast<char*>(W_.head), 32 * 4 * 4);
        }
        if (!f) throw std::runtime_error("Truncated teacher CPU weights");
    }

    bool is_pure_ = false;
    int grid_w_ = 640, grid_h_ = 360, field_w_ = 640, field_h_ = 384, core_h_ = 96, core_w_ = 160;
    CpuWeights W_{};
    std::vector<Slot> slots_;
    std::vector<__fp16> noise_;
    std::vector<__fp16> buf_half_a_, buf_half_b_;
    std::vector<__fp16> buf_y_, buf_q_, buf_k_, buf_v_;
    std::vector<ThreadScratch> scratches_;
    // Reprojection can read an adjacent band. Finish the entire decode before
    // replacing history, then copy disjoint spans on the already awake workers.
    void save_history(const std::vector<float>& edit,const std::vector<float>& proxy,
                      returnal_fast::ThreadPool& pool) {
        const size_t count=edit.size();
        if(count!=prev_edit_.size() || count!=proxy.size() || count!=prev_proxy_.size())
            throw std::runtime_error("Unexpected temporal history geometry");
        auto copy=[&](int band,int bands) {
            const size_t first=count*band/bands;
            const size_t bytes=(count*(band+1)/bands-first)*sizeof(float);
            std::memcpy(prev_edit_.data()+first,edit.data()+first,bytes);
            std::memcpy(prev_proxy_.data()+first,proxy.data()+first,bytes);
        };
        if(fast_host_pipeline_ && count>=3*384*224 && pool.size()>1) pool.parallel_for(copy);
        else copy(0,1);
        prev_published_.reset();
        edit_hist_in_slot_ = false;
        proxy_hist_in_slot_ = false;
        has_prev_=true;
    }
    const float* active_prev_edit() const {
        if (prev_published_ && prev_published_->edit.size() == prev_edit_.size())
            return prev_published_->edit.data();
        if (edit_hist_in_slot_ && !slots_.empty() && slots_[0].edit_grid.size() == prev_edit_.size())
            return slots_[0].edit_grid.data();
        return prev_edit_.data();
    }
    const float* active_prev_proxy() const {
        if (prev_published_ && prev_published_->proxy.size() == prev_proxy_.size())
            return prev_published_->proxy.data();
        if (proxy_hist_in_slot_ && !slots_.empty() && slots_[0].proxy.size() == prev_proxy_.size())
            return slots_[0].proxy.data();
        return prev_proxy_.data();
    }

    std::vector<float> prev_edit_;
    std::vector<float> prev_proxy_;
    std::shared_ptr<const PublishedEffect> prev_published_;
    bool edit_hist_in_slot_ = false;
    bool proxy_hist_in_slot_ = false;
    bool has_prev_ = false;
    bool temporal_reprojection_ = false;
    bool foveated_grid_ = false;
    foveated::Layout foveated_layout_{};
    bool temporal_sigmoid_skip_ = true;
    bool fast_host_pipeline_ = true;
    bool fast_npu_lift_ = true;
    bool area_proxy_ = false;
    bool use_area_4x4_ = false;
    bool anti_flicker_temporal_ = false;
    std::vector<int> gx_box_[4], gy_box_[4];
    float white_point_scale_ = 1.0f;
    bool white_point_active_ = false;
    float white_point_boost_ = 1.0f;
    float white_point_knee_ = 0.80f;
    bool legacy_bright_ = false; // Promoted ON by default (bounded-brightening WP + 254/255 ceiling); opt-out via --legacy-bright
    float nr_style_ = 0.0f;
    float nr_tone_ = 1.0f;
    float nr_structure_ = 1.0f;
    mutable std::atomic<uint64_t> sig_skip_eligible_groups_{0};
    mutable std::atomic<uint64_t> sig_skip_total_groups_{0};

    int src_w_ = 0, src_h_ = 0;
    int fit_w_ = 640, fit_h_ = 360, off_x_ = 0, off_y_ = 0;
    std::vector<int> pack_x0_, pack_x1_, pack_y0_, pack_y1_;
    std::vector<int> gx_off0_, gx_off1_, gy_y0_, gy_y1_;
    std::vector<int> ynat_lo_, ynat_hi_, xnat_lo_, xnat_hi_;
    std::vector<float> ynat_frac_, xnat_frac_, xnat_frac0_;
    std::vector<__fp16> xnat_frac_h_, xnat_frac0_h_;
    mutable std::vector<int> ysh_lo_, ysh_hi_, xsh_lo_, xsh_hi_;
    mutable std::vector<float> ysh_frac_, xsh_frac_, xsh_frac0_;
    mutable std::vector<__fp16> xsh_frac_h_, xsh_frac0_h_;

    // A four-pixel group usually spans <=4 consecutive grid columns, so
    // two byte shuffles per channel can gather both neighbours from one LD3.
    struct ComposeColumns {
        int offset;
        bool wide;
        uint8x16_t lo, hi;
    };
    mutable std::vector<ComposeColumns> compose_columns_;

    void prepare_compose_columns(const int* xlo_axis, const int* xhi_axis, int dx, int first, int end) const {
        if (compose_columns_.size() < size_t(end / 4)) compose_columns_.resize(end / 4);
        // Each lane selects the four bytes of one float. Replicate
        // 4 * relative_column into each byte, then add the byte index.
        const uint8x16_t bytes = {0,1,2,3, 0,1,2,3, 0,1,2,3, 0,1,2,3};
        for (int x = first; x + 4 <= end; x += 4) {
            auto& group = compose_columns_[x / 4];
            const int base = std::clamp(xlo_axis[x] - dx, 0, grid_w_ - 4);
            const int last = std::clamp(xhi_axis[x + 3] - dx, 0, grid_w_ - 1);
            if (last - base >= 4) { // Wide gathers use the scalar fallback.
                group.offset = -1;
                continue;
            }
            group.offset = base * 3;
            auto indices = [&](const int* axis) {
                auto rel = vsubq_s32(vld1q_s32(axis + x), vdupq_n_s32(dx + base));
                rel = vminq_s32(vmaxq_s32(rel, vdupq_n_s32(0)), vdupq_n_s32(3));
                return vaddq_u8(bytes, vreinterpretq_u8_s32(vmulq_n_s32(rel, 0x04040404)));
            };
            group.lo = indices(xlo_axis);
            group.hi = indices(xhi_axis);
        }
    }

    // Expand FP16 neighbours eight pixels at a time. Each lane needs the
    // two little-endian bytes at 2*column and 2*column+1. For severe
    // downscaling the eight pixels may span more than one table.
    void prepare_native_columns(const int* xlo_axis, const int* xhi_axis, int dx, int first, int end) const {
        if (compose_columns_.size() < size_t(end / 8)) compose_columns_.resize(end / 8);
        const uint8x16_t bytes = {0,1,0,1,0,1,0,1,0,1,0,1,0,1,0,1};
        for (int x = first; x + 8 <= end; x += 8) {
            auto& group = compose_columns_[x / 8];
            const int left = std::clamp(xlo_axis[x] - dx, 0, grid_w_ - 1);
            const int last = std::clamp(xhi_axis[x+7] - dx, 0, grid_w_ - 1);
            if (last-left >= 8) {
                group.offset = -1;
                continue;
            }
            group.wide = last-left >= 4;
            const int width = group.wide ? 8 : 4;
            const int base = std::min(left,grid_w_-width);
            group.offset = base*3;
            auto indices = [&](const int* axis) {
                auto four = [&](int start) {
                    return vqmovn_s32(vsubq_s32(vld1q_s32(axis+start), vdupq_n_s32(dx+base)));
                };
                auto rel = vcombine_s16(four(x),four(x+4));
                rel = vminq_s16(vmaxq_s16(rel,vdupq_n_s16(0)),vdupq_n_s16(width-1));
                return vaddq_u8(bytes,vreinterpretq_u8_s16(vmulq_n_s16(rel,0x0202)));
            };
            group.lo = indices(xlo_axis);
            group.hi = indices(xhi_axis);
        }
    }

    struct alignas(64) ComposeBandScratch {
        std::vector<__fp16> h_pb, h_pg, h_pr, h_eb, h_eg, h_er;
        std::vector<__fp16> h_ab, h_ag, h_ar;
        struct CornerRow {
            std::vector<__fp16> lb, lg, lr, hb, hg, hr;
            std::vector<__fp16> elb, elg, elr, ehb, ehg, ehr;
            int gy = -1;
            void ensure(int n) {
                if (int(lb.size()) < n) {
                    lb.resize(n); lg.resize(n); lr.resize(n); hb.resize(n); hg.resize(n); hr.resize(n);
                    elb.resize(n); elg.resize(n); elr.resize(n); ehb.resize(n); ehg.resize(n); ehr.resize(n);
                }
            }
        } cr[2];
        void ensure_fast(int pad_w) {
            const size_t n = size_t(2) * size_t(pad_w);
            if (h_pb.size() < n) {
                h_pb.resize(n); h_pg.resize(n); h_pr.resize(n);
                h_eb.resize(n); h_eg.resize(n); h_er.resize(n);
            }
        }
        void ensure_amb(int pad_w) {
            const size_t n = size_t(2) * size_t(pad_w);
            if (h_ab.size() < n) {
                h_ab.resize(n); h_ag.resize(n); h_ar.resize(n);
            }
        }
        void ensure_native(int pad_w) {
            cr[0].ensure(pad_w);
            cr[1].ensure(pad_w);
        }
    };
    struct AmbientGridCache {
        const float* src_ptr = nullptr;
        uint64_t sample_hash = 0;
        int src_gw = 0, src_gh = 0;
        int w = 0, h = 0;
        std::vector<float> rgb;
        std::vector<float> tmp;
        std::vector<float> col_acc;
    };
    mutable AmbientGridCache amb_cache_;
    struct AsyncDisplayTemporalState {
        int w = 0, h = 0;
        const float* last_src_edit = nullptr;
        uint64_t last_src_hash = 0;
        bool valid = false;
        std::vector<float> prev_edit;
        std::vector<float> prev_proxy;
        std::vector<float> tmp_edit;
        void reset() { valid = false; last_src_edit = nullptr; last_src_hash = 0; }
    };
    mutable AsyncDisplayTemporalState async_disp_hist_;
    mutable std::vector<int> amb_xlo_, amb_xhi_, amb_ylo_, amb_yhi_;
    mutable std::vector<float> amb_xfr_, amb_xfr0_, amb_yfr_, amb_bx_, amb_by_;
    mutable std::vector<__fp16> amb_bx_h_;
    mutable std::vector<float> async_edit_buf_, async_proxy_buf_;

    void reset_async_display_history() const { async_disp_hist_.reset(); }

    // Display-side 1-frame motion-compensated temporal edit stabilizer (~0.08 ms @ 640x360,
    // L2/L3-resident, zero full-res reads): eliminates 12.5 Hz NPU keyframe swap strobe and
    // frame-to-frame warp/foliage shimmer on static & tracked surfaces while resetting
    // instantaneously on moving edges (md >= 0.09) and hard scene cuts.
    void stabilize_async_display_edit(float* edit_inout, const float* cur_proxy,
                                      const float* src_edit_key, returnal_fast::ThreadPool& pool) const {
        if (!anti_flicker_temporal_ || !edit_inout || !cur_proxy || grid_w_ <= 0 || grid_h_ <= 0) return;
        const int gw = grid_w_, gh = grid_h_;
        const size_t n_floats = size_t(gw) * size_t(gh) * 3;
        uint64_t sh = 14695981039346656037ull;
        if (src_edit_key && n_floats >= 16) {
            const size_t step = std::max<size_t>(1, n_floats / 16);
            for (size_t i = 0; i < n_floats; i += step) {
                uint32_t bits = 0;
                std::memcpy(&bits, src_edit_key + i, sizeof(bits));
                sh ^= bits; sh *= 1099511628211ull;
            }
        }
        auto& H = async_disp_hist_;
        auto store_fresh = [&]() {
            H.w = gw; H.h = gh;
            H.last_src_edit = src_edit_key;
            H.last_src_hash = sh;
            H.prev_edit.assign(edit_inout, edit_inout + n_floats);
            H.prev_proxy.assign(cur_proxy, cur_proxy + n_floats);
            H.valid = true;
        };
        if (!H.valid || H.w != gw || H.h != gh ||
            H.prev_edit.size() != n_floats || H.prev_proxy.size() != n_floats) {
            store_fresh();
            return;
        }
        // Estimate fast 1-display-frame shift from previous displayed proxy -> current proxy.
        int ddx = 0, ddy = 0;
        float sdx = 0.0f, sdy = 0.0f;
        const bool matched = estimate_shift_data(H.prev_proxy.data(), cur_proxy, ddx, ddy, true,
                                                 pan::Mode::Guarded, nullptr, nullptr, &sdx, &sdy);
        const bool continuous = matched || hexen::is_continuous_scene(H.prev_proxy.data(), cur_proxy, gw, gh);
        if (!continuous) {
            store_fresh();
            return;
        }
        const bool src_changed = (src_edit_key != H.last_src_edit || sh != H.last_src_hash);
        const float tot_dx = matched ? (float(ddx) + sdx) : 0.0f;
        const float tot_dy = matched ? (float(ddy) + sdy) : 0.0f;
        const bool use_sub = matched && !foveated_grid_ && (std::fabs(sdx) >= 0.04f || std::fabs(sdy) >= 0.04f);

        // 1. Sparse whole-frame DC jump stabilization on NPU keyframe swaps (eliminates 12.5 Hz brightness strobe).
        float dc_corr[3] = {0.0f, 0.0f, 0.0f};
        {
            double cur_p_s[3]{}, prev_p_s[3]{}, cur_e_s[3]{}, prev_e_s[3]{};
            int cnt = 0;
            const int sx_step = std::max(2, gw / 48), sy_step = std::max(2, gh / 28);
            for (int y = sy_step; y < gh - sy_step; y += sy_step) {
                const int py = std::clamp(y - (matched ? ddy : 0), 0, gh - 1);
                const float* cp = cur_proxy + size_t(y) * size_t(gw) * 3;
                const float* pp = H.prev_proxy.data() + size_t(py) * size_t(gw) * 3;
                const float* ce = edit_inout + size_t(y) * size_t(gw) * 3;
                const float* pe = H.prev_edit.data() + size_t(py) * size_t(gw) * 3;
                for (int x = sx_step; x < gw - sx_step; x += sx_step) {
                    const int px = std::clamp(x - (matched ? ddx : 0), 0, gw - 1);
                    const float d = std::fabs(cp[x*3+0] - pp[px*3+0]) +
                                    std::fabs(cp[x*3+1] - pp[px*3+1]) +
                                    std::fabs(cp[x*3+2] - pp[px*3+2]);
                    if (matched && d > 0.12f) continue;
                    for (int ch = 0; ch < 3; ++ch) {
                        cur_p_s[ch] += cp[x*3+ch]; prev_p_s[ch] += pp[px*3+ch];
                        cur_e_s[ch] += ce[x*3+ch]; prev_e_s[ch] += pe[px*3+ch];
                    }
                    ++cnt;
                }
            }
            if (cnt >= 32) {
                const float inv = 1.0f / float(cnt);
                const float src_dc =
                    std::fabs(float(cur_p_s[0] - prev_p_s[0]) * inv) +
                    std::fabs(float(cur_p_s[1] - prev_p_s[1]) * inv) +
                    std::fabs(float(cur_p_s[2] - prev_p_s[2]) * inv);
                const float dc_gate = std::clamp(1.0f - std::max(0.0f, src_dc - 0.010f) * 14.0f, 0.0f, 1.0f);
                const float a_dc = (src_changed ? 0.72f : 0.55f) * dc_gate;
                for (int ch = 0; ch < 3; ++ch) {
                    const float dm = float(prev_e_s[ch] - cur_e_s[ch]) * inv;
                    dc_corr[ch] = std::clamp(a_dc * dm, -0.025f, 0.025f);
                }
            }
        }

        // 2. Per-cell motion-compensated temporal EMA (0% ghosting on moving objects via tight md gate).
        if (H.tmp_edit.size() != n_floats) H.tmp_edit.resize(n_floats);
        const float base_a = src_changed ? 0.62f : 0.48f;
        const int stride = gw * 3;
        const float* prev_p_all = H.prev_proxy.data();
        const float* prev_e_all = H.prev_edit.data();
        float* tmp_e_all = H.tmp_edit.data();

        pool.parallel_for([&](int band, int bands) {
            const int y0 = (gh * band) / bands;
            const int y1 = (gh * (band + 1)) / bands;
            const float32x4_t v_zero = vdupq_n_f32(0.0f);
            const float32x4_t v_one = vdupq_n_f32(1.0f);
            const float32x4_t v_025 = vdupq_n_f32(0.25f);
            const float32x4_t v_third = vdupq_n_f32(1.0f / 3.0f);
            const float32x4_t v_floor = vdupq_n_f32(0.018f);
            const float32x4_t v_slope = vdupq_n_f32(14.0f);
            const float32x4_t v_eknee = vdupq_n_f32(0.045f);
            const float32x4_t v_eslope = vdupq_n_f32(6.0f);
            const float32x4_t v_ba = vdupq_n_f32(base_a);
            const float32x4_t v_dc0 = vdupq_n_f32(dc_corr[0]);
            const float32x4_t v_dc1 = vdupq_n_f32(dc_corr[1]);
            const float32x4_t v_dc2 = vdupq_n_f32(dc_corr[2]);

            for (int y = y0; y < y1; ++y) {
                const float* cp_row = cur_proxy + size_t(y) * stride;
                float* ce_row = edit_inout + size_t(y) * stride;
                float* out_row = tmp_e_all + size_t(y) * stride;
                if (!matched) {
                    for (int x = 0; x < gw; ++x) {
                        const int xi = x * 3;
                        const float r = ce_row[xi + 0] + dc_corr[0];
                        const float g = ce_row[xi + 1] + dc_corr[1];
                        const float b = ce_row[xi + 2] + dc_corr[2];
                        ce_row[xi + 0] = r; ce_row[xi + 1] = g; ce_row[xi + 2] = b;
                        out_row[xi + 0] = r; out_row[xi + 1] = g; out_row[xi + 2] = b;
                    }
                    continue;
                }
                const float sy_f = float(y) - tot_dy;
                const bool y_in = (sy_f >= 0.0f && sy_f <= float(gh - 1));
                const int sy0 = use_sub ? std::clamp(int(std::floor(sy_f)), 0, gh - 1) : (y - ddy);
                const int sy1 = use_sub ? std::min(gh - 1, sy0 + 1) : sy0;
                const float fy = use_sub ? (sy_f - float(sy0)) : 0.0f;
                const float fy0 = 1.0f - fy;
                const float* pp0 = (y_in && sy0 >= 0 && sy0 < gh) ? (prev_p_all + size_t(sy0) * stride) : nullptr;
                const float* pp1 = (y_in && sy1 >= 0 && sy1 < gh) ? (prev_p_all + size_t(sy1) * stride) : nullptr;
                const float* pe0 = (y_in && sy0 >= 0 && sy0 < gh) ? (prev_e_all + size_t(sy0) * stride) : nullptr;
                const float* pe1 = (y_in && sy1 >= 0 && sy1 < gh) ? (prev_e_all + size_t(sy1) * stride) : nullptr;

                int x = 0;
                if (!use_sub && pp0) {
                    const int x_beg = std::clamp(ddx, 0, gw);
                    const int x_end = std::clamp(gw + ddx, 0, gw);
                    for (; x < x_beg; ++x) {
                        const int xi = x * 3;
                        ce_row[xi+0] += dc_corr[0]; ce_row[xi+1] += dc_corr[1]; ce_row[xi+2] += dc_corr[2];
                        out_row[xi+0] = ce_row[xi+0]; out_row[xi+1] = ce_row[xi+1]; out_row[xi+2] = ce_row[xi+2];
                    }
                    for (; x + 4 <= x_end; x += 4) {
                        const int xi = x * 3, sx = (x - ddx) * 3;
                        const float32x4x3_t cp = vld3q_f32(cp_row + xi);
                        const float32x4x3_t pp = vld3q_f32(pp0 + sx);
                        float32x4x3_t ce = vld3q_f32(ce_row + xi);
                        const float32x4x3_t pe = vld3q_f32(pe0 + sx);
                        ce.val[0] = vaddq_f32(ce.val[0], v_dc0);
                        ce.val[1] = vaddq_f32(ce.val[1], v_dc1);
                        ce.val[2] = vaddq_f32(ce.val[2], v_dc2);
                        const float32x4_t md = vaddq_f32(
                            vaddq_f32(vabdq_f32(cp.val[0], pp.val[0]), vabdq_f32(cp.val[1], pp.val[1])),
                            vabdq_f32(cp.val[2], pp.val[2]));
                        const float32x4_t gate = vminq_f32(v_one, vmaxq_f32(v_zero,
                            vfmsq_f32(v_one, vmaxq_f32(v_zero, vsubq_f32(md, v_floor)), v_slope)));
                        const float32x4_t ed = vmulq_f32(
                            vaddq_f32(vaddq_f32(vabdq_f32(ce.val[0], pe.val[0]), vabdq_f32(ce.val[1], pe.val[1])),
                                      vabdq_f32(ce.val[2], pe.val[2])), v_third);
                        const float32x4_t eg = vminq_f32(v_one, vmaxq_f32(v_025,
                            vfmsq_f32(v_one, vmaxq_f32(v_zero, vsubq_f32(ed, v_eknee)), v_eslope)));
                        const float32x4_t a = vmulq_f32(vmulq_f32(v_ba, vmulq_f32(gate, gate)), eg);
                        ce.val[0] = vfmaq_f32(ce.val[0], vsubq_f32(pe.val[0], ce.val[0]), a);
                        ce.val[1] = vfmaq_f32(ce.val[1], vsubq_f32(pe.val[1], ce.val[1]), a);
                        ce.val[2] = vfmaq_f32(ce.val[2], vsubq_f32(pe.val[2], ce.val[2]), a);
                        vst3q_f32(ce_row + xi, ce);
                        vst3q_f32(out_row + xi, ce);
                    }
                }
                for (; x < gw; ++x) {
                    const int xi = x * 3;
                    float er = ce_row[xi + 0] + dc_corr[0];
                    float eg = ce_row[xi + 1] + dc_corr[1];
                    float eb = ce_row[xi + 2] + dc_corr[2];
                    const float sx_f = float(x) - tot_dx;
                    if (pp0 && sx_f >= 0.0f && sx_f <= float(gw - 1)) {
                        float pr, pg, pb, per, peg, peb;
                        if (!use_sub) {
                            const int si = std::clamp(x - ddx, 0, gw - 1) * 3;
                            pr = pp0[si+0]; pg = pp0[si+1]; pb = pp0[si+2];
                            per = pe0[si+0]; peg = pe0[si+1]; peb = pe0[si+2];
                        } else {
                            const int sx0 = int(std::floor(sx_f));
                            const int sx1 = std::min(gw - 1, sx0 + 1);
                            const float fx = sx_f - float(sx0), fx0 = 1.0f - fx;
                            const float w00 = fy0*fx0, w01 = fy0*fx, w10 = fy*fx0, w11 = fy*fx;
                            const int i0 = sx0*3, i1 = sx1*3;
                            pr = pp0[i0+0]*w00 + pp0[i1+0]*w01 + pp1[i0+0]*w10 + pp1[i1+0]*w11;
                            pg = pp0[i0+1]*w00 + pp0[i1+1]*w01 + pp1[i0+1]*w10 + pp1[i1+1]*w11;
                            pb = pp0[i0+2]*w00 + pp0[i1+2]*w01 + pp1[i0+2]*w10 + pp1[i1+2]*w11;
                            per = pe0[i0+0]*w00 + pe0[i1+0]*w01 + pe1[i0+0]*w10 + pe1[i1+0]*w11;
                            peg = pe0[i0+1]*w00 + pe0[i1+1]*w01 + pe1[i0+1]*w10 + pe1[i1+1]*w11;
                            peb = pe0[i0+2]*w00 + pe0[i1+2]*w01 + pe1[i0+2]*w10 + pe1[i1+2]*w11;
                        }
                        const float md = std::fabs(cp_row[xi+0] - pr) + std::fabs(cp_row[xi+1] - pg) + std::fabs(cp_row[xi+2] - pb);
                        const float gate = std::clamp(1.0f - std::max(0.0f, md - 0.018f) * 14.0f, 0.0f, 1.0f);
                        const float ed = (std::fabs(er - per) + std::fabs(eg - peg) + std::fabs(eb - peb)) * (1.0f / 3.0f);
                        const float ed_g = std::clamp(1.0f - std::max(0.0f, ed - 0.045f) * 6.0f, 0.25f, 1.0f);
                        const float a = base_a * gate * gate * ed_g;
                        er += a * (per - er);
                        eg += a * (peg - eg);
                        eb += a * (peb - eb);
                    }
                    ce_row[xi + 0] = er; ce_row[xi + 1] = eg; ce_row[xi + 2] = eb;
                    out_row[xi + 0] = er; out_row[xi + 1] = eg; out_row[xi + 2] = eb;
                }
            }
        });
        H.prev_edit.swap(H.tmp_edit);
        H.prev_proxy.assign(cur_proxy, cur_proxy + n_floats);
        H.last_src_edit = src_edit_key;
        H.last_src_hash = sh;
    }

    // Grid-space motion-gated two-band Async warp (~0.08 ms @ 640x360 on 8T, zero extra full-res
    // reads!): compares current area-proxy directly against warped old area-proxy at identical
    // resolution so aligned fine textures (stone/grass/armor) keep 100% crisp detail while
    // moved foreground objects, parallax edges, and newly revealed pan borders cross-fade cleanly
    // into the smooth L2-cached quarter-res ambient field with zero sharp ghosting and zero blanking.
    bool build_async_two_band_grid(const float* edit_ptr, const float* proxy_ptr,
                                   const float* cur_proxy,
                                   int shift_dx, int shift_dy, float sub_dx, float sub_dy,
                                   const LocalMotion* motion, int surf_lock, float async_amb_k,
                                   returnal_fast::ThreadPool& pool) const {
        if (!cur_proxy || grid_w_ <= 0 || grid_h_ <= 0) return false;
        const bool zero_shift = (shift_dx == 0 && shift_dy == 0 &&
                                 std::fabs(sub_dx) < 1e-4f && std::fabs(sub_dy) < 1e-4f && !motion);
        if (zero_shift && cur_proxy == proxy_ptr) {
            if (!anti_flicker_temporal_) return false;
            const size_t n_f = size_t(grid_w_) * size_t(grid_h_) * 3;
            if (!async_disp_hist_.valid || async_disp_hist_.w != grid_w_ || async_disp_hist_.h != grid_h_) {
                if (async_edit_buf_.size() != n_f) async_edit_buf_.resize(n_f);
                std::memcpy(async_edit_buf_.data(), edit_ptr, n_f * sizeof(float));
                stabilize_async_display_edit(async_edit_buf_.data(), cur_proxy, edit_ptr, pool);
                return false;
            }
            if (async_edit_buf_.size() != n_f) async_edit_buf_.resize(n_f);
            if (async_proxy_buf_.size() != n_f) async_proxy_buf_.resize(n_f);
            std::memcpy(async_edit_buf_.data(), edit_ptr, n_f * sizeof(float));
            std::memcpy(async_proxy_buf_.data(), proxy_ptr, n_f * sizeof(float));
            stabilize_async_display_edit(async_edit_buf_.data(), cur_proxy, edit_ptr, pool);
            return true;
        }
        ensure_ambient_grid(edit_ptr, nullptr, pool);
        const size_t n_floats = size_t(grid_w_) * size_t(grid_h_) * 3;
        if (async_edit_buf_.size() != n_floats) async_edit_buf_.resize(n_floats);
        if (async_proxy_buf_.size() != n_floats) async_proxy_buf_.resize(n_floats);
        const int gw = grid_w_, gh = grid_h_, stride = gw * 3;
        const int aw = amb_cache_.w, ah = amb_cache_.h;
        const float sx_a = float(aw) / float(gw), sy_a = float(ah) / float(gh);
        const float tot_dx = float(shift_dx) + sub_dx;
        const float tot_dy = float(shift_dy) + sub_dy;
        const bool use_sub = (!foveated_grid_) && (std::fabs(sub_dx) >= 1e-4f || std::fabs(sub_dy) >= 1e-4f);
        const float d_floor = (surf_lock >= 2) ? 0.05f : (surf_lock == 1 ? 0.08f : 0.13f);
        const float d_slope = (surf_lock >= 2) ? 5.8f  : (surf_lock == 1 ? 4.5f  : 3.4f);
        const float* amb_rgb = amb_cache_.rgb.data();

        // Precompute horizontal ambient & pan-border LUT once per frame (<=640 cells, ~2 us).
        amb_xlo_.resize(size_t(gw));
        amb_xhi_.resize(size_t(gw));
        amb_xfr_.resize(size_t(gw));
        amb_bx_.resize(size_t(gw));
        for (int x = 0; x < gw; ++x) {
            const float gx_raw = float(x) - tot_dx;
            const float oob_x = std::max(0.0f, std::max(-gx_raw, gx_raw - float(gw - 1)));
            amb_bx_[size_t(x)] = std::clamp(1.0f - oob_x * 0.25f, 0.0f, 1.0f);
            const float gx_c = std::clamp(gx_raw, 0.0f, float(gw - 1));
            const float ax_f = std::clamp((gx_c + 0.5f) * sx_a - 0.5f, 0.0f, float(aw - 1));
            const int ax0 = int(std::floor(ax_f));
            amb_xlo_[size_t(x)] = ax0 * 3;
            amb_xhi_[size_t(x)] = std::min(aw - 1, ax0 + 1) * 3;
            amb_xfr_[size_t(x)] = ax_f - float(ax0);
        }
        const int* axlo_p = amb_xlo_.data();
        const int* axhi_p = amb_xhi_.data();
        const float* axfr_p = amb_xfr_.data();
        const float* bx_p = amb_bx_.data();

        pool.parallel_for([&](int band, int bands) {
            const int y0 = (gh * band) / bands;
            const int y1 = (gh * (band + 1)) / bands;
            const float32x4_t v_zero = vdupq_n_f32(0.0f);
            const float32x4_t v_one = vdupq_n_f32(1.0f);
            const float32x4_t v_dfloor = vdupq_n_f32(d_floor);
            const float32x4_t v_dslope = vdupq_n_f32(d_slope);
            for (int y = y0; y < y1; ++y) {
                const float gy_raw = float(y) - tot_dy;
                const float oob_y = std::max(0.0f, std::max(-gy_raw, gy_raw - float(gh - 1)));
                const float by = std::clamp(1.0f - oob_y * 0.25f, 0.0f, 1.0f);
                const float gy_c = std::clamp(gy_raw, 0.0f, float(gh - 1));
                const int gy0 = use_sub ? int(std::floor(gy_c)) : std::clamp(y - shift_dy, 0, gh - 1);
                const int gy1 = use_sub ? std::min(gh - 1, gy0 + 1) : gy0;
                const float fy = use_sub ? (gy_c - float(gy0)) : 0.0f;
                const float fy0 = 1.0f - fy;

                const float* op0 = motion ? motion->row(proxy_ptr, gy0, stride, true) : (proxy_ptr + size_t(gy0) * stride);
                const float* op1 = (gy1 == gy0) ? op0 : (motion ? motion->row(proxy_ptr, gy1, stride, true) : (proxy_ptr + size_t(gy1) * stride));
                const float* oe0 = motion ? motion->row(edit_ptr, gy0, stride, false) : (edit_ptr + size_t(gy0) * stride);
                const float* oe1 = (gy1 == gy0) ? oe0 : (motion ? motion->row(edit_ptr, gy1, stride, false) : (edit_ptr + size_t(gy1) * stride));

                const float ay_f = std::clamp((gy_c + 0.5f) * sy_a - 0.5f, 0.0f, float(ah - 1));
                const int ay0 = int(std::floor(ay_f));
                const int ay1 = std::min(ah - 1, ay0 + 1);
                const float afy = ay_f - float(ay0), afy0 = 1.0f - afy;
                const float* ar0 = amb_rgb + size_t(ay0) * size_t(aw) * 3;
                const float* ar1 = amb_rgb + size_t(ay1) * size_t(aw) * 3;

                const float* cp_row = cur_proxy + size_t(y) * stride;
                float* out_e_row = async_edit_buf_.data() + size_t(y) * stride;
                float* out_p_row = async_proxy_buf_.data() + size_t(y) * stride;

                auto blend_cell = [&](int x, float pr, float pg, float pb, float er, float eg, float eb, float bw) {
                    const int xi = x * 3;
                    const float cr = cp_row[xi + 0], cg = cp_row[xi + 1], cb = cp_row[xi + 2];
                    const float dg = std::fabs(cr - pr) + std::fabs(cg - pg) + std::fabs(cb - pb);
                    float m = std::clamp(1.0f - std::max(0.0f, dg - d_floor) * d_slope, 0.0f, 1.0f) * bw;
                    if (m >= 0.999f) {
                        out_e_row[xi + 0] = er; out_e_row[xi + 1] = eg; out_e_row[xi + 2] = eb;
                        out_p_row[xi + 0] = pr; out_p_row[xi + 1] = pg; out_p_row[xi + 2] = pb;
                        return;
                    }
                    m = m * m * (3.0f - 2.0f * m);
                    const int ai0 = axlo_p[x], ai1 = axhi_p[x];
                    const float afx = axfr_p[x], afx0 = 1.0f - afx;
                    const float aw00 = afy0 * afx0, aw01 = afy0 * afx, aw10 = afy * afx0, aw11 = afy * afx;
                    float abr = (ar0[ai0 + 0]*aw00 + ar0[ai1 + 0]*aw01 + ar1[ai0 + 0]*aw10 + ar1[ai1 + 0]*aw11) * async_amb_k;
                    float abg = (ar0[ai0 + 1]*aw00 + ar0[ai1 + 1]*aw01 + ar1[ai0 + 1]*aw10 + ar1[ai1 + 1]*aw11) * async_amb_k;
                    float abb = (ar0[ai0 + 2]*aw00 + ar0[ai1 + 2]*aw01 + ar1[ai0 + 2]*aw10 + ar1[ai1 + 2]*aw11) * async_amb_k;
                    // Self-verified color-guided joint-bilateral disocclusion fill (8 tight local taps at
                    // +-3 cardinals and +-6 diagonals, only when mismatch weight > 12%): pulls verified
                    // same-material shading from nearby validly-matched surfaces without bleeding across
                    // silhouette boundaries (e.g. keeps green sleeves sharp and never bleeds wagon wood onto skin).
                    if (m < 0.88f) {
                        float jbr = 0.f, jbg = 0.f, jbb = 0.f, jbw = 0.f;
                        static constexpr int kRing[8][2] = {
                            {-3, 0}, {3, 0}, {0, -3}, {0, 3},
                            {-8, -8}, {8, -8}, {-8, 8}, {8, 8}
                        };
                        static constexpr float kRingW[8] = {
                            1.4f, 1.4f, 1.4f, 1.4f,
                            0.9f, 0.9f, 0.9f, 0.9f
                        };
                        for (int k = 0; k < 8; ++k) {
                            const int cx_s = std::clamp(x + kRing[k][0], 0, gw - 1);
                            const int cy_s = std::clamp(y + kRing[k][1], 0, gh - 1);
                            const int sx = std::clamp(cx_s - shift_dx, 0, gw - 1);
                            const int sy = std::clamp(cy_s - shift_dy, 0, gh - 1);
                            const float* sp_row = motion ? motion->row(proxy_ptr, sy, stride, true)
                                                         : (proxy_ptr + size_t(sy) * stride);
                            const float sr = sp_row[sx * 3 + 0], sg = sp_row[sx * 3 + 1], sb = sp_row[sx * 3 + 2];
                            const float cd = std::fabs(cr - sr) + std::fabs(cg - sg) + std::fabs(cb - sb);
                            if (cd < 0.19f) {
                                const float* tap_cur = cur_proxy + size_t(cy_s) * stride + size_t(cx_s) * 3;
                                const float self_d = std::fabs(tap_cur[0] - sr) + std::fabs(tap_cur[1] - sg) + std::fabs(tap_cur[2] - sb);
                                if (self_d < 0.15f) {
                                    const float w_tap = kRingW[k] / (1.0f + 130.0f * cd * cd);
                                    const float* se_row = motion ? motion->row(edit_ptr, sy, stride, false)
                                                                 : (edit_ptr + size_t(sy) * stride);
                                    jbr += se_row[sx * 3 + 0] * w_tap;
                                    jbg += se_row[sx * 3 + 1] * w_tap;
                                    jbb += se_row[sx * 3 + 2] * w_tap;
                                    jbw += w_tap;
                                }
                            }
                        }
                        if (jbw > 0.12f) {
                            const float inv_w = 0.92f / jbw;
                            const float jbc = std::clamp(jbw * 0.90f, 0.0f, 1.0f);
                            const float omj = 1.0f - jbc;
                            abr = (jbr * inv_w) * jbc + abr * omj;
                            abg = (jbg * inv_w) * jbc + abg * omj;
                            abb = (jbb * inv_w) * jbc + abb * omj;
                        }
                    }
                    if (surf_lock > 0 && m > 0.0f) {
                        const float ey = 0.25f * er + 0.50f * eg + 0.25f * eb;
                        er = ey + (er - ey) * m;
                        eg = ey + (eg - ey) * m;
                        eb = ey + (eb - ey) * m;
                    }
                    const float om = 1.0f - m;
                    out_e_row[xi + 0] = er * m + abr * om;
                    out_e_row[xi + 1] = eg * m + abg * om;
                    out_e_row[xi + 2] = eb * m + abb * om;
                    out_p_row[xi + 0] = pr * m + cr * om;
                    out_p_row[xi + 1] = pg * m + cg * om;
                    out_p_row[xi + 2] = pb * m + cb * om;
                };

                int x = 0;
                if (!use_sub && by >= 0.999f) {
                    const int x_in_beg = std::clamp(shift_dx, 0, gw);
                    const int x_in_end = std::clamp(gw + shift_dx, 0, gw);
                    for (; x < x_in_beg; ++x) {
                        const int gx0 = std::clamp(x - shift_dx, 0, gw - 1) * 3;
                        blend_cell(x, op0[gx0], op0[gx0 + 1], op0[gx0 + 2],
                                   oe0[gx0], oe0[gx0 + 1], oe0[gx0 + 2], bx_p[x]);
                    }
                    for (; x + 4 <= x_in_end; x += 4) {
                        const int sx = (x - shift_dx) * 3;
                        const int xi = x * 3;
                        const float32x4x3_t cp = vld3q_f32(cp_row + xi);
                        const float32x4x3_t op = vld3q_f32(op0 + sx);
                        const float32x4_t dg = vaddq_f32(
                            vaddq_f32(vabdq_f32(cp.val[0], op.val[0]), vabdq_f32(cp.val[1], op.val[1])),
                            vabdq_f32(cp.val[2], op.val[2]));
                        const float32x4_t vm = vminq_f32(v_one, vmaxq_f32(v_zero,
                            vfmsq_f32(v_one, vmaxq_f32(v_zero, vsubq_f32(dg, v_dfloor)), v_dslope)));
                        if (vminvq_f32(vm) >= 0.999f) {
                            vst3q_f32(out_e_row + xi, vld3q_f32(oe0 + sx));
                            vst3q_f32(out_p_row + xi, op);
                        } else {
                            for (int i = 0; i < 4; ++i) {
                                const int g = (x + i - shift_dx) * 3;
                                blend_cell(x + i, op0[g], op0[g + 1], op0[g + 2],
                                           oe0[g], oe0[g + 1], oe0[g + 2], 1.0f);
                            }
                        }
                    }
                }
                for (; x < gw; ++x) {
                    const float bw = std::min(by, bx_p[x]);
                    float pr, pg, pb, er, eg, eb;
                    if (!use_sub) {
                        const int gx0 = std::clamp(x - shift_dx, 0, gw - 1) * 3;
                        pr = op0[gx0 + 0]; pg = op0[gx0 + 1]; pb = op0[gx0 + 2];
                        er = oe0[gx0 + 0]; eg = oe0[gx0 + 1]; eb = oe0[gx0 + 2];
                    } else {
                        const float gx_c = std::clamp(float(x) - tot_dx, 0.0f, float(gw - 1));
                        const int gx0 = int(std::floor(gx_c));
                        const int gx1 = std::min(gw - 1, gx0 + 1);
                        const float fx = gx_c - float(gx0), fx0 = 1.0f - fx;
                        const float w00 = fy0 * fx0, w01 = fy0 * fx, w10 = fy * fx0, w11 = fy * fx;
                        const int i0 = gx0 * 3, i1 = gx1 * 3;
                        pr = op0[i0 + 0]*w00 + op0[i1 + 0]*w01 + op1[i0 + 0]*w10 + op1[i1 + 0]*w11;
                        pg = op0[i0 + 1]*w00 + op0[i1 + 1]*w01 + op1[i0 + 1]*w10 + op1[i1 + 1]*w11;
                        pb = op0[i0 + 2]*w00 + op0[i1 + 2]*w01 + op1[i0 + 2]*w10 + op1[i1 + 2]*w11;
                        er = oe0[i0 + 0]*w00 + oe0[i1 + 0]*w01 + oe1[i0 + 0]*w10 + oe1[i1 + 0]*w11;
                        eg = oe0[i0 + 1]*w00 + oe0[i1 + 1]*w01 + oe1[i0 + 1]*w10 + oe1[i1 + 1]*w11;
                        eb = oe0[i0 + 2]*w00 + oe0[i1 + 2]*w01 + oe1[i0 + 2]*w10 + oe1[i1 + 2]*w11;
                    }
                    blend_cell(x, pr, pg, pb, er, eg, eb, bw);
                }
            }
        });
        stabilize_async_display_edit(async_edit_buf_.data(), cur_proxy, edit_ptr, pool);
        return true;
    }

    // Quarter-res (~160x90 @ 640x360 = 172 KB L2-resident) broad ambient lighting field,
    // computed once per NPU publication (~0.08 ms / 80 ms = 0.001 ms/frame amortized).
    void ensure_ambient_grid(const float* edit_ptr, const overlay_extras::OverlayPostView* post_view,
                             returnal_fast::ThreadPool& pool) const {
        const int aw = std::max(16, grid_w_ / 4);
        const int ah = std::max(12, grid_h_ / 4);
        const size_t n_cells = size_t(grid_w_) * size_t(grid_h_) * 3;
        const bool has_img = post_view && post_view->image.active();
        uint64_t h = 14695981039346656037ull;
        auto mix = [&](uint64_t v) { h ^= v; h *= 1099511628211ull; };
        mix(uint64_t(grid_w_));
        mix(uint64_t(grid_h_));
        if (has_img) {
            mix(uint64_t(uint8_t(post_view->image.lighting)) |
                (uint64_t(uint8_t(post_view->image.color)) << 8) |
                (uint64_t(uint8_t(post_view->image.detail)) << 16) |
                (uint64_t(uint8_t(post_view->image.highlights)) << 24));
        }
        if (n_cells >= 16) {
            const size_t step = std::max<size_t>(1, n_cells / 16);
            for (size_t i = 0; i < n_cells; i += step) {
                uint32_t bits = 0;
                std::memcpy(&bits, edit_ptr + i, sizeof(bits));
                mix(bits);
            }
        }
        if (amb_cache_.src_ptr == edit_ptr && amb_cache_.sample_hash == h &&
            amb_cache_.src_gw == grid_w_ && amb_cache_.src_gh == grid_h_ &&
            amb_cache_.w == aw && amb_cache_.h == ah &&
            amb_cache_.rgb.size() == size_t(aw) * size_t(ah) * 3) {
            return;
        }
        amb_cache_.src_ptr = edit_ptr;
        amb_cache_.sample_hash = h;
        amb_cache_.src_gw = grid_w_;
        amb_cache_.src_gh = grid_h_;
        amb_cache_.w = aw;
        amb_cache_.h = ah;
        amb_cache_.rgb.resize(size_t(aw) * size_t(ah) * 3);
        const float lum_scale = has_img ? (0.01f * float(post_view->image.lighting)) : 1.0f;
        const float chr_scale = has_img ? (0.01f * float(post_view->image.color) * 0.32f) : 0.32f;
        // Single-threaded L2-resident downsample + 2-pass separable box blur on tiny quarter-res
        // grid (<=160x90 = 14.4K cells -> ~0.04 ms total, zero thread-pool barriers, zero mallocs!).
        for (int ay = 0; ay < ah; ++ay) {
            const int gy0 = (ay * grid_h_) / ah;
            const int gy1 = std::max(gy0 + 1, ((ay + 1) * grid_h_) / ah);
            float* dst = amb_cache_.rgb.data() + size_t(ay) * size_t(aw) * 3;
            for (int ax = 0; ax < aw; ++ax) {
                const int gx0 = (ax * grid_w_) / aw;
                const int gx1 = std::max(gx0 + 1, ((ax + 1) * grid_w_) / aw);
                float sr = 0.f, sg = 0.f, sb = 0.f;
                int cnt = 0;
                for (int gy = gy0; gy < gy1; ++gy) {
                    const float* row = edit_ptr + size_t(gy) * size_t(grid_w_) * 3;
                    for (int gx = gx0; gx < gx1; ++gx) {
                        sr += row[gx * 3 + 0];
                        sg += row[gx * 3 + 1];
                        sb += row[gx * 3 + 2];
                        ++cnt;
                    }
                }
                const float inv = 1.0f / float(cnt);
                dst[ax * 3 + 0] = sr * inv;
                dst[ax * 3 + 1] = sg * inv;
                dst[ax * 3 + 2] = sb * inv;
            }
        }
        const int radius = std::clamp(aw / 24, 3, 7);
        const size_t total_amb = size_t(aw) * size_t(ah) * 3;
        if (amb_cache_.tmp.size() != total_amb) amb_cache_.tmp.resize(total_amb);
        const size_t row_stride = size_t(aw) * 3;
        if (amb_cache_.col_acc.size() < row_stride) amb_cache_.col_acc.resize(row_stride);
        const float inv_k = 1.0f / float(2 * radius + 1);
        for (int pass = 0; pass < 2; ++pass) {
            const float* src_p = amb_cache_.rgb.data();
            float* tmp_p = amb_cache_.tmp.data();
            for (int y = 0; y < ah; ++y) {
                const float* sr = src_p + size_t(y) * row_stride;
                float* tr = tmp_p + size_t(y) * row_stride;
                float a0 = 0.f, a1 = 0.f, a2 = 0.f;
                for (int k = -radius; k <= radius; ++k) {
                    const int cx = std::clamp(k, 0, aw - 1) * 3;
                    a0 += sr[cx + 0]; a1 += sr[cx + 1]; a2 += sr[cx + 2];
                }
                tr[0] = a0 * inv_k; tr[1] = a1 * inv_k; tr[2] = a2 * inv_k;
                for (int x = 1; x < aw; ++x) {
                    const int xa = std::min(aw - 1, x + radius) * 3;
                    const int xs = std::max(0, x - radius - 1) * 3;
                    a0 += sr[xa + 0] - sr[xs + 0];
                    a1 += sr[xa + 1] - sr[xs + 1];
                    a2 += sr[xa + 2] - sr[xs + 2];
                    tr[x * 3 + 0] = a0 * inv_k;
                    tr[x * 3 + 1] = a1 * inv_k;
                    tr[x * 3 + 2] = a2 * inv_k;
                }
            }
            float* acc = amb_cache_.col_acc.data();
            std::fill_n(acc, row_stride, 0.0f);
            for (int k = -radius; k <= radius; ++k) {
                const float* r = tmp_p + size_t(std::clamp(k, 0, ah - 1)) * row_stride;
                for (size_t i = 0; i < row_stride; ++i) acc[i] += r[i];
            }
            float* dst_p = amb_cache_.rgb.data();
            for (size_t i = 0; i < row_stride; ++i) dst_p[i] = acc[i] * inv_k;
            for (int y = 1; y < ah; ++y) {
                const float* ra = tmp_p + size_t(std::min(ah - 1, y + radius)) * row_stride;
                const float* rs = tmp_p + size_t(std::max(0, y - radius - 1)) * row_stride;
                float* ro = dst_p + size_t(y) * row_stride;
                for (size_t i = 0; i < row_stride; ++i) {
                    acc[i] += ra[i] - rs[i];
                    ro[i] = acc[i] * inv_k;
                }
            }
        }
        (void)pool;
        const size_t n_amb = size_t(aw) * size_t(ah);
        float* p = amb_cache_.rgb.data();
        for (size_t i = 0; i < n_amb; ++i) {
            const float r = p[i * 3 + 0], g = p[i * 3 + 1], b = p[i * 3 + 2];
            const float y_raw = 0.25f * r + 0.50f * g + 0.25f * b;
            const float y = y_raw * lum_scale;
            p[i * 3 + 0] = y + (r - y_raw) * chr_scale;
            p[i * 3 + 1] = y + (g - y_raw) * chr_scale;
            p[i * 3 + 2] = y + (b - y_raw) * chr_scale;
        }
    }

    void prepare_async_axes(int pad_w, int shift_dx, int shift_dy, float sub_dx, float sub_dy,
                            const int* xlo_p, const float* xfr_p, int eff_dx,
                            const int* ylo_p, const float* yfr_p, int eff_dy,
                            bool ambient_only) const {
        const int aw = amb_cache_.w, ah = amb_cache_.h;
        const float sx_a = float(aw) / float(grid_w_);
        const float sy_a = float(ah) / float(grid_h_);
        const float sx_g = float(fit_w_) / float(src_w_);
        const float sy_g = float(fit_h_) / float(src_h_);
        const float tot_dx = ambient_only ? 0.0f : (float(shift_dx) + sub_dx);
        const float tot_dy = ambient_only ? 0.0f : (float(shift_dy) + sub_dy);
        const float max_gx = float(grid_w_ - 1);
        const float max_gy = float(grid_h_ - 1);
        const float max_ax = float(aw - 1);
        const float max_ay = float(ah - 1);
        amb_xlo_.resize(size_t(src_w_));
        amb_xhi_.resize(size_t(src_w_));
        amb_xfr_.resize(size_t(src_w_));
        amb_xfr0_.resize(size_t(src_w_));
        amb_bx_h_.assign(size_t(pad_w), (__fp16)1.0f);
        amb_bx_.assign(size_t(src_w_), 1.0f);
        for (int x = 0; x < src_w_; ++x) {
            const float gx_raw = foveated_grid_
                ? (float(xlo_p[x]) + xfr_p[x] - float(ambient_only ? 0 : eff_dx))
                : (float(off_x_) + (float(x) + 0.5f) * sx_g - 0.5f - tot_dx);
            if (!ambient_only) {
                const float oob = std::max(0.0f, std::max(-gx_raw, gx_raw - max_gx));
                const float bw = std::clamp(1.0f - oob * 0.25f, 0.0f, 1.0f);
                amb_bx_[size_t(x)] = bw;
                amb_bx_h_[size_t(x)] = (__fp16)bw;
            }
            const float gx_c = std::clamp(gx_raw, 0.0f, max_gx);
            const float ax = std::clamp((gx_c + 0.5f) * sx_a - 0.5f, 0.0f, max_ax);
            const int a0 = int(std::floor(ax));
            amb_xlo_[size_t(x)] = a0;
            amb_xhi_[size_t(x)] = std::min(aw - 1, a0 + 1);
            const float f = ax - float(a0);
            amb_xfr_[size_t(x)] = f;
            amb_xfr0_[size_t(x)] = 1.0f - f;
        }
        amb_ylo_.resize(size_t(src_h_));
        amb_yhi_.resize(size_t(src_h_));
        amb_yfr_.resize(size_t(src_h_));
        amb_by_.assign(size_t(src_h_), 1.0f);
        for (int y = 0; y < src_h_; ++y) {
            const float gy_raw = foveated_grid_
                ? (float(ylo_p[y]) + yfr_p[y] - float(ambient_only ? 0 : eff_dy))
                : (float(off_y_) + (float(y) + 0.5f) * sy_g - 0.5f - tot_dy);
            if (!ambient_only) {
                const float oob = std::max(0.0f, std::max(-gy_raw, gy_raw - max_gy));
                amb_by_[size_t(y)] = std::clamp(1.0f - oob * 0.25f, 0.0f, 1.0f);
            }
            const float gy_c = std::clamp(gy_raw, 0.0f, max_gy);
            const float ay = std::clamp((gy_c + 0.5f) * sy_a - 0.5f, 0.0f, max_ay);
            const int a0 = int(std::floor(ay));
            amb_ylo_[size_t(y)] = a0;
            amb_yhi_[size_t(y)] = std::min(ah - 1, a0 + 1);
            amb_yfr_[size_t(y)] = ay - float(a0);
        }
    }
    mutable std::vector<float> tuned_rows_;
    mutable std::vector<ComposeBandScratch> compose_scratches_;

    struct BridgeAxisCache {
        int w1 = 0, h1 = 0, off1_x = 0, off1_y = 0, fit1_w = 0, fit1_h = 0;
        int w2 = 0, h2 = 0, off2_x = 0, off2_y = 0, fit2_w = 0, fit2_h = 0;
        bool legacy_unaligned = false;
        std::vector<int> x0_3, x1_3, y0, y1;
        std::vector<float> wx, wx0, wy, wy0;
    } bridge_cache_;
};

}  // namespace universal_teacher
