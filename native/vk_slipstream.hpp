#pragma once

// Platform-neutral Vulkan Slipstream Framewarp motion-field bridge and cadence/contention pacer.
// Zero Windows or D3D types so Android, Linux, and Windows Vulkan callers share the exact same logic.
//
// Design:
//   1. VkSlipField converts dense 8x8 short-step motion tiles (from vk_flow_steps QCOM v1 GPU
//      or CPU fallback) directly into the 5x3 regional slipstream::Flow velocity grid, then applies
//      slipstream::Camera temporal consistency, spatial neighbor consensus, multi-layer separation,
//      uniform-pan collapse, and a 1-tile-dilated stationary HUD/foreground hold bitmask.
//   2. VkSlipPacer governs midpoint fill admission under WDDM Node-0 / GPU queue contention:
//      verifies steady cadence (ticks >= 2), PowerGate headroom, retired real-frame fence, live
//      queue-residence service budget, and exponential cooldown on any fill overrun or overlap.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "flow_steps.hpp"
#include "slipstream.hpp"

namespace hexen::vk_slip {

// GPU-side UBO payload (592 bytes, std140 layout) uploaded to binding 5 of vkApexWarp.
// Matches vk_apex_reconstruct.frag (#ifdef APEX_SLIP_WARP) byte-for-byte.
struct alignas(16) WarpUboData {
    uint32_t shifts[16] = {};     // 15 packed Q6 int16 (dx, dy) half-step shifts + 1 pad
    uint32_t warp_mask = 0;       // bits 0..14 region mask; bit 15 active; bit 16 uniform;
                                  // bit 17 strict separate-layer; bit 19 stationary hold mask
    uint32_t step_cols = 0;       // 8x8 step tile columns (e.g. 80 at 640x360)
    uint32_t step_rows = 0;       // 8x8 step tile rows (e.g. 45 at 640x360)
    uint32_t hold_enabled = 0;    // 1 when hold_bits contains a valid dilated stationary mask
    uint32_t hold_bits[128] = {}; // 1 bit per 8x8 tile (up to 4096 tiles; 80x45 = 3600 tiles)
};
static_assert(sizeof(WarpUboData) == 592u, "WarpUboData must remain 592 bytes std140");

struct FieldResult {
    uint32_t warp_mask = 0;       // 0 if rejected / not ready
    unsigned support = 0;         // number of supported 5x3 regions (0..15)
    bool uniform = false;         // true when all 15 regions collapsed to one shift (bit 16)
    bool separate_layers = false; // true when multi-layer strict mode active (bit 17)
    bool has_hold_mask = false;   // true when stationary HUD hold bits are populated (bit 19)
    uint32_t held_tiles = 0;      // count of held 8x8 tiles (after 1-tile dilation)
    std::array<uint32_t, 16> shifts{};
    std::array<uint32_t, 128> hold_bits{};

    bool valid() const { return (warp_mask & 0x8000u) != 0u && support >= 10u; }

    WarpUboData to_ubo(uint32_t cols, uint32_t rows) const {
        WarpUboData u{};
        std::memcpy(u.shifts, shifts.data(), sizeof(u.shifts));
        u.warp_mask = warp_mask;
        u.step_cols = cols;
        u.step_rows = rows;
        u.hold_enabled = has_hold_mask ? 1u : 0u;
        std::memcpy(u.hold_bits, hold_bits.data(), sizeof(u.hold_bits));
        return u;
    }
};

// Converts consecutive dense short-step tile grids (from vk_flow_steps) into 5x3 Slipstream
// regional shift fields with zero extra GPU motion search and zero alpha-channel packing.
class VkSlipField {
public:
    static constexpr uint32_t kBitActive   = 0x08000u; // bit 15
    static constexpr uint32_t kBitUniform  = 0x10000u; // bit 16
    static constexpr uint32_t kBitSeparate = 0x20000u; // bit 17
    static constexpr uint32_t kBitHoldMask = 0x80000u; // bit 19 (matches DX12 viewPad.y & 524288)
    static constexpr unsigned kMinShippingSupport = 10u;
    static constexpr uint32_t kMaxHoldTiles = 128u * 32u; // 4096 tiles

    void reset() {
        prior_ = {};
        prev_stamp_ms_ = 0.0;
        prev_interval_ms_ = 0.0;
        last_result_ = {};
        last_cols_ = 0;
        last_rows_ = 0;
    }

    const FieldResult& last_result() const { return last_result_; }
    uint32_t last_cols() const { return last_cols_; }
    uint32_t last_rows() const { return last_rows_; }

    // Aggregate packed 8x8 short-step tiles into 15 native-resolution slipstream::Flow votes.
    // Convention: step tile (dx, dy) satisfies cur(x,y) ~= prev(x - dx, y - dy) in grid2 cells.
    static std::array<slipstream::Flow, 15> aggregate_regions(
        const uint32_t* tiles, int cols, int rows,
        int grid_w, int grid_h, int src_w, int src_h) {
        std::array<slipstream::Flow, 15> out{};
        if (!tiles || cols <= 0 || rows <= 0 || grid_w < 64 || grid_h < 64 || src_w < 64 || src_h < 64) {
            return out;
        }
        // Match vk_apex_reconstruct.frag letterbox fit exactly.
        const int fit_w = std::min(grid_w, (src_w * grid_h + src_h / 2) / src_h);
        const int fit_h = std::min(grid_h, (src_h * grid_w + src_w / 2) / src_w);
        if (fit_w <= 0 || fit_h <= 0) return out;
        const float off_x = float(grid_w - fit_w) * 0.5f;
        const float off_y = float(grid_h - fit_h) * 0.5f;
        const float scale_x = float(src_w) / float(fit_w);
        const float scale_y = float(src_h) / float(fit_h);

        int dx_buf[512];
        int dy_buf[512];

        for (int ry = 0; ry < 3; ++ry) {
            const float gy0 = off_y + (float(ry) / 3.0f) * float(fit_h);
            const float gy1 = off_y + (float(ry + 1) / 3.0f) * float(fit_h);
            const int ty0 = std::clamp(int(std::floor(gy0 / 8.0f)), 0, rows - 1);
            const int ty1 = std::clamp(int(std::ceil(gy1 / 8.0f)), ty0 + 1, rows);
            for (int rx = 0; rx < 5; ++rx) {
                const float gx0 = off_x + (float(rx) / 5.0f) * float(fit_w);
                const float gx1 = off_x + (float(rx + 1) / 5.0f) * float(fit_w);
                const int tx0 = std::clamp(int(std::floor(gx0 / 8.0f)), 0, cols - 1);
                const int tx1 = std::clamp(int(std::ceil(gx1 / 8.0f)), tx0 + 1, cols);

                int n_tot = 0, n_acc = 0, n_still = 0, n_mov = 0;
                for (int ty = ty0; ty < ty1; ++ty) {
                    const uint32_t* row = tiles + size_t(ty) * size_t(cols);
                    for (int tx = tx0; tx < tx1; ++tx) {
                        ++n_tot;
                        const auto t = hexen::flow_steps::unpack_tile(row[tx]);
                        if (!t.accepted) continue;
                        ++n_acc;
                        if (t.dx == 0 && t.dy == 0) {
                            ++n_still;
                        } else if (n_mov < 512) {
                            dx_buf[n_mov] = int(t.dx);
                            dy_buf[n_mov] = int(t.dy);
                            ++n_mov;
                        }
                    }
                }
                if (n_tot == 0 || n_acc * 10 < n_tot * 4) continue; // <40% accepted: cut/noisy/occluded
                if (n_still * 10 >= n_acc * 4) continue;            // >=40% stationary: HUD or still patch
                if (n_mov < 3) continue;

                std::sort(dx_buf, dx_buf + n_mov);
                std::sort(dy_buf, dy_buf + n_mov);
                const int med_x = dx_buf[n_mov / 2];
                const int med_y = dy_buf[n_mov / 2];
                if (std::abs(med_x) >= 38 || std::abs(med_y) >= 38) continue; // saturated search border

                // Verify spatial coherence around the median & compute inlier mean.
                int n_inlier = 0;
                double sum_x = 0.0, sum_y = 0.0;
                for (int ty = ty0; ty < ty1; ++ty) {
                    const uint32_t* row = tiles + size_t(ty) * size_t(cols);
                    for (int tx = tx0; tx < tx1; ++tx) {
                        const auto t = hexen::flow_steps::unpack_tile(row[tx]);
                        if (!t.accepted || (t.dx == 0 && t.dy == 0)) continue;
                        if (std::abs(int(t.dx) - med_x) <= 1 && std::abs(int(t.dy) - med_y) <= 1) {
                            sum_x += double(t.dx);
                            sum_y += double(t.dy);
                            ++n_inlier;
                        }
                    }
                }
                if (n_inlier * 10 < n_acc * 5) continue; // <50% coherent inliers

                const float vx = float((sum_x / double(n_inlier)) * double(scale_x));
                const float vy = float((sum_y / double(n_inlier)) * double(scale_y));
                const float speed = std::max(std::abs(vx), std::abs(vy));
                if (speed < 1.25f) continue; // sub-pixel noise floor

                // Mark wide=true when speed exceeds native 1x patch radius (8 source px), matching Camera tolerances.
                out[size_t(ry * 5 + rx)] = slipstream::Flow{vx, vy, true, speed > 8.0f};
            }
        }
        return out;
    }

    // Build 1-tile-dilated stationary HUD/foreground hold mask directly from 8x8 short-step tiles.
    // A tile is held if it is accepted & stationary (dx==0 && dy==0) inside a moving region,
    // plus a 3x3 1-tile halo around stationary tiles to prevent bleed along crisp HUD borders.
    static uint32_t build_hold_bits(
        const uint32_t* tiles, int cols, int rows,
        uint32_t region_mask, int grid_w, int grid_h, int src_w, int src_h,
        std::array<uint32_t, 128>& out_bits) {
        out_bits.fill(0u);
        if (!tiles || cols <= 0 || rows <= 0 || uint32_t(cols * rows) > kMaxHoldTiles) return 0u;
        const int fit_w = std::min(grid_w, (src_w * grid_h + src_h / 2) / src_h);
        const int fit_h = std::min(grid_h, (src_h * grid_w + src_w / 2) / src_w);
        if (fit_w <= 0 || fit_h <= 0) return 0u;
        const float off_x = float(grid_w - fit_w) * 0.5f;
        const float off_y = float(grid_h - fit_h) * 0.5f;

        std::array<uint8_t, kMaxHoldTiles> core{};
        int core_cnt = 0;
        for (int ty = 0; ty < rows; ++ty) {
            const float cy = (float(ty) * 8.0f + 4.0f - off_y) / float(fit_h);
            const int ry = std::clamp(int(std::floor(cy * 3.0f)), 0, 2);
            const uint32_t* row = tiles + size_t(ty) * size_t(cols);
            for (int tx = 0; tx < cols; ++tx) {
                const float cx = (float(tx) * 8.0f + 4.0f - off_x) / float(fit_w);
                const int rx = std::clamp(int(std::floor(cx * 5.0f)), 0, 4);
                const int ridx = ry * 5 + rx;
                if (!(region_mask & (1u << ridx))) continue;
                const auto t = hexen::flow_steps::unpack_tile(row[tx]);
                // Accepted zero-motion tile inside a moving region = stationary HUD or static object!
                if (t.accepted && t.dx == 0 && t.dy == 0) {
                    core[size_t(ty * cols + tx)] = 1u;
                    ++core_cnt;
                }
            }
        }
        if (core_cnt == 0) return 0u;

        // 3x3 dilation (1 tile halo) — mirrors DX12 csHoldMask's 1-cell dilation.
        uint32_t held = 0u;
        for (int ty = 0; ty < rows; ++ty) {
            for (int tx = 0; tx < cols; ++tx) {
                bool h = false;
                for (int dy = -1; dy <= 1 && !h; ++dy) {
                    const int ny = ty + dy;
                    if (ny < 0 || ny >= rows) continue;
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int nx = tx + dx;
                        if (nx < 0 || nx >= cols) continue;
                        if (core[size_t(ny * cols + nx)]) { h = true; break; }
                    }
                }
                if (h) {
                    const uint32_t idx = uint32_t(ty * cols + tx);
                    out_bits[idx >> 5u] |= (1u << (idx & 31u));
                    ++held;
                }
            }
        }
        return held;
    }

    // Advance by one consecutive real capture's short-step field at timestamp `time_ms`.
    // Returns a valid FieldResult (support >= 10) only when two consecutive intervals agree.
    FieldResult advance(const uint32_t* tiles, int cols, int rows,
                        int grid_w, int grid_h, int src_w, int src_h,
                        double time_ms, bool enable_hold_mask = true) {
        FieldResult res{};
        last_cols_ = uint32_t(std::max(0, cols));
        last_rows_ = uint32_t(std::max(0, rows));

        const double dt = (prev_stamp_ms_ > 0.0) ? (time_ms - prev_stamp_ms_) : 0.0;
        const bool fresh = (prev_stamp_ms_ > 0.0 && dt >= 12.0 && dt <= 60.0);
        const float ratio = (fresh && prev_interval_ms_ > 0.0) ? float(dt / prev_interval_ms_) : 0.0f;
        const bool comparable = (ratio >= 0.60f && ratio <= 1.65f);

        const auto cur = aggregate_regions(tiles, cols, rows, grid_w, grid_h, src_w, src_h);
        const auto prev = prior_;
        prior_ = cur;
        prev_stamp_ms_ = time_ms;
        prev_interval_ms_ = fresh ? dt : 0.0;

        if (!comparable) {
            last_result_ = res;
            return res;
        }

        // Temporal velocity consistency check (exact slipstream::Camera agreement tolerances,
        // widened slightly by 0.55 grid cell for integer short-step quantization).
        const float q_pad = 0.55f * float(src_w) / float(std::max(1, std::min(grid_w, (src_w * grid_h + src_h / 2) / src_h)));
        std::array<slipstream::Flow, 15> stable_votes{};
        unsigned stable_cnt = 0;
        for (int i = 0; i < 15; ++i) {
            const auto& v = cur[size_t(i)];
            const auto& p = prev[size_t(i)];
            if (!v.valid || !p.valid) continue;
            if (v.x * p.x + v.y * p.y <= 0.0f) continue; // direction reversal veto
            const float tol = ((v.wide || p.wide) ? 2.0f : 0.65f) + q_pad + 0.19f * v.speed();
            if (v.agrees(p, ratio, tol)) {
                stable_votes[size_t(i)] = v;
                ++stable_cnt;
            }
        }

        if (stable_cnt < kMinShippingSupport) {
            last_result_ = res;
            return res;
        }

        // Reuse slipstream::Camera's exact spatial consensus & multi-layer separation logic.
        slipstream::Camera cam{};
        auto pred = cam.consensus(stable_votes);
        if (pred.support >= kMinShippingSupport && (pred.mask & kBitActive)) {
            res.warp_mask = pred.mask;
            res.support = pred.support;
            res.shifts = cam.shifts;
            res.separate_layers = false;
        } else {
            // Multi-layer fallback: distinct depth layers with >=10 supported regions,
            // strictly separated (bit 17 = 0x20000, zero cross-layer interpolation).
            const uint32_t lmask = slipstream::Camera::layer_mask(stable_votes, prev, false);
            const unsigned lcnt = slipstream::Camera::population(lmask);
            if (lcnt < kMinShippingSupport) {
                last_result_ = res;
                return res;
            }
            res.shifts.fill(0u);
            for (int i = 0; i < 15; ++i) {
                if (lmask & (1u << i)) {
                    res.shifts[size_t(i)] = slipstream::Camera::encode(0.5f * stable_votes[size_t(i)].x,
                                                                       0.5f * stable_votes[size_t(i)].y);
                }
            }
            res.warp_mask = lmask | kBitActive | kBitSeparate;
            res.support = lcnt;
            res.separate_layers = true;
        }

        // Uniform pan collapse (bit 16 = 0x10000): if all 15 regions are supported and agree
        // within 0.45 half-step px of their median, collapse to uniform shift for fastest path.
        if ((res.warp_mask & 0x7FFFu) == 0x7FFFu) {
            float sx[15], sy[15];
            for (int i = 0; i < 15; ++i) {
                sx[i] = float(int16_t(res.shifts[size_t(i)] & 0xFFFFu)) / 64.0f;
                sy[i] = float(int16_t(res.shifts[size_t(i)] >> 16u)) / 64.0f;
            }
            float mx[15], my[15];
            std::memcpy(mx, sx, sizeof(mx));
            std::memcpy(my, sy, sizeof(my));
            std::sort(mx, mx + 15);
            std::sort(my, my + 15);
            const float medx = mx[7], medy = my[7];
            bool all_close = true;
            for (int i = 0; i < 15; ++i) {
                if (std::fabs(sx[i] - medx) > 0.45f || std::fabs(sy[i] - medy) > 0.45f) {
                    all_close = false;
                    break;
                }
            }
            if (all_close) {
                const uint32_t u = slipstream::Camera::encode(medx, medy);
                res.shifts.fill(u);
                res.warp_mask = 0x7FFFu | kBitActive | kBitUniform;
                res.uniform = true;
                res.separate_layers = false;
            }
        }

        // Optional stationary HUD/foreground hold mask directly from 8x8 short-step tiles.
        if (enable_hold_mask && res.valid()) {
            const uint32_t held = build_hold_bits(
                tiles, cols, rows, res.warp_mask & 0x7FFFu,
                grid_w, grid_h, src_w, src_h, res.hold_bits);
            // Ignore pathological full-screen hold (>65% tiles held means scene isn't panning cleanly).
            const uint32_t max_reasonable = uint32_t((uint64_t(cols) * uint64_t(rows) * 65u) / 100u);
            if (held > 0u && held <= max_reasonable) {
                res.held_tiles = held;
                res.has_hold_mask = true;
                res.warp_mask |= kBitHoldMask;
            } else if (held > max_reasonable) {
                res = {}; // Too much stationary foreground — do not warp this frame.
            }
        }

        last_result_ = res;
        return res;
    }

private:
    std::array<slipstream::Flow, 15> prior_{};
    double prev_stamp_ms_ = 0.0;
    double prev_interval_ms_ = 0.0;
    FieldResult last_result_{};
    uint32_t last_cols_ = 0;
    uint32_t last_rows_ = 0;
};

// WDDM Node-0 contention, refresh-phase & cadence governor for Vulkan Slipstream fills.
// Snaps midpoint fill submission onto the live DWM display refresh lattice so fills
// complete before the intermediate vblank without ever displacing the real frame.
struct VkSlipPacer {
    enum class Veto : int {
        Ready = 0,
        Power = 1,
        Cadence = 2,
        Cooldown = 3,
        RealBusy = 4,
        Budget = 5,
        Motion = 6,
        Phase = 7,
        Count = 8,
    };

    static const char* veto_label(Veto v) {
        switch (v) {
            case Veto::Ready:    return "Active";
            case Veto::Power:    return "Power/Thermal limit";
            case Veto::Cadence:  return "Awaiting steady cadence";
            case Veto::Cooldown: return "Cooling down after overrun";
            case Veto::RealBusy: return "Protecting real frame";
            case Veto::Budget:   return "GPU contention budget";
            case Veto::Motion:   return "Awaiting suitable pan";
            case Veto::Phase:    return "Refresh phase window missed";
            default:             return "Standby";
        }
    }

    struct Plan {
        Veto veto = Veto::Cadence;
        double due_ms = 0.0;           // target midpoint submission timestamp (now_ms scale)
        double cutoff_ms = 0.0;        // hard pre-acquire abort deadline beyond which fill is skipped
        double fill_budget_ms = 0.0;
        double target_vblank_ms = 0.0; // targeted intermediate display vblank (0 if phase unavailable)
        double real_vblank_ms = 0.0;   // estimated real-frame scanout vblank (0 if phase unavailable)
        bool phase_aligned = false;
        int ticks = 0;
        slipstream::PowerGate::Hold power_hold = slipstream::PowerGate::Ready;

        bool allow() const { return veto == Veto::Ready; }
    };

    static constexpr int kRingSize = 16;
    static constexpr double kDwmLatchMarginMs = 1.5;

    slipstream::PowerGate power_gate{};
    bool strict_power = true;
    double prev_source_ms = 0.0;
    double refresh_ms = 0.0;
    int ticks = 0;
    int steady = 0;
    int cooldown = 0;
    int debt = 0;
    double real_gpu_ewma_ms = 1.4;
    double real_service_ewma_ms = 2.0;
    double fill_gpu_ewma_ms = 1.2;
    bool has_service_sample = false;
    bool has_fill_sample = false;
    std::array<double, kRingSize> fill_gpu_ring{};
    int fill_gpu_count = 0;
    int fill_gpu_head = 0;
    std::array<double, kRingSize> queue_wait_ring{};
    int queue_wait_count = 0;
    int queue_wait_head = 0;

    void reset() {
        prev_source_ms = 0.0;
        ticks = 0;
        steady = 0;
        cooldown = 0;
        debt = 0;
    }

    static double ring_pct(const std::array<double, kRingSize>& ring, int count, double q, double fallback) {
        if (count <= 0) return fallback;
        std::array<double, kRingSize> tmp{};
        const int n = std::min(count, kRingSize);
        for (int i = 0; i < n; ++i) tmp[size_t(i)] = ring[size_t(i)];
        std::sort(tmp.begin(), tmp.begin() + n);
        const int idx = std::clamp(int(std::ceil(q * double(n))) - 1, 0, n - 1);
        return tmp[size_t(idx)];
    }

    double fill_gpu_p50_ms() const { return ring_pct(fill_gpu_ring, fill_gpu_count, 0.50, fill_gpu_ewma_ms); }
    double fill_gpu_p75_ms() const { return ring_pct(fill_gpu_ring, fill_gpu_count, 0.75, fill_gpu_ewma_ms); }
    double queue_overhead_p50_ms() const {
        const double ewma_q = std::max(0.0, real_service_ewma_ms - real_gpu_ewma_ms);
        return ring_pct(queue_wait_ring, queue_wait_count, 0.50, ewma_q);
    }

    void observe_real_gpu(double gpu_ms, double service_ms) {
        if (gpu_ms > 0.05 && gpu_ms < 50.0) {
            real_gpu_ewma_ms = 0.75 * real_gpu_ewma_ms + 0.25 * gpu_ms;
        }
        if (service_ms > 0.05 && service_ms < 80.0) {
            if (!has_service_sample) {
                real_service_ewma_ms = service_ms;
                has_service_sample = true;
            } else {
                // Fast attack on rising WDDM Node-0 contention, gentler decay when clearing.
                const double a = (service_ms > real_service_ewma_ms) ? 0.55 : 0.25;
                real_service_ewma_ms += a * (service_ms - real_service_ewma_ms);
            }
            const double qwait = std::max(0.0, service_ms - real_gpu_ewma_ms);
            queue_wait_ring[size_t(queue_wait_head)] = qwait;
            queue_wait_head = (queue_wait_head + 1) % kRingSize;
            if (queue_wait_count < kRingSize) ++queue_wait_count;
        }
    }

    void observe_fill_complete(double fill_gpu_ms, double fill_wall_ms, double source_dt_ms, bool overlapped_next_real) {
        if (fill_gpu_ms > 0.05 && fill_gpu_ms < 50.0) {
            if (!has_fill_sample) {
                fill_gpu_ewma_ms = fill_gpu_ms;
                has_fill_sample = true;
            } else {
                const double a = (fill_gpu_ms > fill_gpu_ewma_ms) ? 0.50 : 0.25;
                fill_gpu_ewma_ms += a * (fill_gpu_ms - fill_gpu_ewma_ms);
            }
            fill_gpu_ring[size_t(fill_gpu_head)] = fill_gpu_ms;
            fill_gpu_head = (fill_gpu_head + 1) % kRingSize;
            if (fill_gpu_count < kRingSize) ++fill_gpu_count;
        }
        const bool overrun = overlapped_next_real ||
                             (fill_wall_ms > std::min(0.45 * source_dt_ms, source_dt_ms - 4.0)) ||
                             (fill_gpu_ms > 10.5);
        if (overrun) {
            debt = std::min(4, debt + 1);
            cooldown = std::max(cooldown, 1 << debt); // 2, 4, 8, 16 real frames
        } else if (debt > 0) {
            --debt;
        }
    }

    void note_preempted_late() {
        debt = std::min(4, debt + 1);
        cooldown = std::max(cooldown, 1 << debt);
    }

    double estimated_fill_budget_ms() const {
        const double queue_overhead = std::max(0.0, real_service_ewma_ms - real_gpu_ewma_ms);
        return std::max(2.5, std::max(fill_gpu_ewma_ms, fill_gpu_p75_ms()) + queue_overhead + 2.0);
    }

    Plan evaluate(double source_ms, double present_ms, double now_ms, double display_period_ms,
                  int ac, double soc_watts, double power_stamp_ms, bool hot,
                  bool prev_fill_still_busy, bool bypass_power_for_lab = false,
                  double display_remaining_ms = -1.0,
                  bool strict_fifo = true) {
        Plan p{};
        const double dt = (prev_source_ms > 0.0) ? (source_ms - prev_source_ms) : 0.0;
        prev_source_ms = source_ms;

        if (!bypass_power_for_lab) {
            power_gate.strict_ceiling = strict_power;
            const auto hold = power_gate.evaluate(ac, soc_watts, power_stamp_ms, now_ms, hot);
            p.power_hold = hold;
            if (hold != slipstream::PowerGate::Ready) {
                steady = 0;
                if (hold == slipstream::PowerGate::Thermal || hold == slipstream::PowerGate::Ceiling) {
                    cooldown = std::max(cooldown, 12);
                }
                p.veto = Veto::Power;
                return p;
            }
        }

        // Must have a valid display refresh period (e.g. 8.33 ms @ 120 Hz, 16.67 ms @ 60 Hz)
        // and a sub-refresh source cadence (ticks >= 2, 1.85*refresh <= dt <= 60 ms).
        if (!(display_period_ms >= 3.0 && display_period_ms <= 25.0) ||
            !(dt >= 1.85 * display_period_ms && dt <= 60.0)) {
            steady = 0;
            ticks = 0;
            p.veto = Veto::Cadence;
            return p;
        }
        const int n = int(std::round(dt / display_period_ms));
        const bool regular = (n >= 2 && n <= 7) && (std::fabs(dt - double(n) * display_period_ms) < 0.30 * display_period_ms);
        const bool same = (refresh_ms > 0.0 && std::fabs(refresh_ms - display_period_ms) < 0.15 && ticks == n);
        refresh_ms = display_period_ms;
        ticks = n;
        p.ticks = n;
        steady = (regular && same) ? std::min(12, steady + 1) : (regular ? 1 : 0);

        if (prev_fill_still_busy) {
            note_preempted_late();
            p.veto = Veto::RealBusy;
            return p;
        }
        if (cooldown > 0) {
            --cooldown;
            p.veto = Veto::Cooldown;
            return p;
        }
        if (steady < 4) {
            p.veto = Veto::Cadence;
            return p;
        }

        const double budget = estimated_fill_budget_ms();
        const double next_source_est = source_ms + dt;
        p.fill_budget_ms = budget;

        const double next_real_margin = strict_fifo ? 2.5 : 1.5;

        // Refresh-phase-aware midpoint placement: snap fill completion ahead of the exact
        // intermediate DWM refresh boundary (v_mid = v_real + (ticks/2)*period), while
        // strictly submitting AFTER v_real has latched the real frame. Under FIFO_LATEST_READY
        // a late fill is superseded; under strict FIFO (the fifo_wait2 default) a late fill
        // stays queued ahead of the next real frame and would delay it by a full refresh, so
        // strict_fifo enforces zero slack past mid_cutoff and a wider next-real margin.
        if (display_remaining_ms >= 0.0 && display_remaining_ms <= display_period_ms * 1.25 && n >= 3) {
            const double next_vblank = now_ms + display_remaining_ms;
            const double real_finish_est = present_ms + std::max(real_gpu_ewma_ms, 1.0);
            const double k_real = std::max(0.0, std::ceil((real_finish_est + kDwmLatchMarginMs - next_vblank) / display_period_ms));
            const double v_real = next_vblank + k_real * display_period_ms;
            const int mid_steps = (n >= 4) ? (n / 2) : 2; // 30->60 Hz: +2 refreshes (16.67 ms); 40 Hz @ 120: +2
            const double v_mid = v_real + double(mid_steps) * display_period_ms;
            const double est_exec = std::max(1.2, fill_gpu_p75_ms() + queue_overhead_p50_ms());
            const double target_complete = v_mid - kDwmLatchMarginMs;
            const double earliest_safe = v_real + 0.5;
            const double ideal_submit = target_complete - est_exec;
            const double mid_cutoff = target_complete - std::max(1.0, strict_fifo ? est_exec : fill_gpu_p50_ms());
            const double next_real_cutoff = next_source_est - budget - next_real_margin;

            p.real_vblank_ms = v_real;
            p.target_vblank_ms = v_mid;
            p.phase_aligned = true;
            p.due_ms = std::max(earliest_safe, ideal_submit);
            p.cutoff_ms = std::min(mid_cutoff + (strict_fifo ? 0.0 : 1.0), next_real_cutoff);

            // Abort cleanly before vkAcquireNextImageKHR if the fill cannot finish inside
            // (v_real + 0.5 .. v_mid - 1.5) or risks colliding with the next real capture.
            if (earliest_safe + est_exec > target_complete + (strict_fifo ? 0.0 : 0.75) || now_ms > p.cutoff_ms) {
                p.veto = (next_source_est - std::max(now_ms, p.due_ms) < (budget + next_real_margin))
                    ? Veto::Budget : Veto::Phase;
                return p;
            }
            if ((next_source_est - std::max(now_ms, p.due_ms)) < (budget + next_real_margin)) {
                p.veto = Veto::Budget;
                return p;
            }
            p.veto = Veto::Ready;
            return p;
        }

        // Legacy fallback when display vblank phase is unavailable (or ticks == 2).
        const double due = slipstream::deadline(source_ms, present_ms, dt, display_period_ms);
        const double cutoff = std::min(due + (strict_fifo ? 1.5 : 2.5), next_source_est - budget - next_real_margin);
        p.due_ms = due;
        p.cutoff_ms = cutoff;

        // If Node-0 queue service time + fill cost cannot finish safely before next real capture, veto!
        if (now_ms > cutoff || (next_source_est - std::max(now_ms, due)) < (budget + next_real_margin)) {
            p.veto = Veto::Budget;
            return p;
        }

        p.veto = Veto::Ready;
        return p;
    }
};

} // namespace hexen::vk_slip
