#pragma once
// Compact local-only motion proxy clip recorder & reader (HexEn r38 Step 1).
//
// Stores compact grid2 (e.g. 640x360) RGB FP16 proxy frames with monotonic timestamps
// and per-draw alignment/correction-source metadata so offline replay tools can run the
// real CpuShortStepMatcher, StepChainHistory, GPU catch-up emulation, and motion_match_eval
// on real game frames without committing or shipping any game pixels.
//
// Zero Windows/D3D/Vulkan dependencies (portable across Windows ARM64, Linux, Android).
// NEVER commit recorded .hxmclip files (store strictly under git-ignored results/).

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace hexen::motion_clip {

static constexpr char     kMagic[8]   = {'H', 'E', 'X', 'M', 'C', '0', '0', '1'};
static constexpr uint32_t kVersion    = 1u;
static constexpr uint32_t kRecProxy   = 1u;
static constexpr uint32_t kRecDraw    = 2u;

#pragma pack(push, 1)
struct FileHeader {
    char     magic[8];
    uint32_t version;
    uint32_t grid_w;
    uint32_t grid_h;
    uint32_t flags;
    uint64_t reserved;
};

struct RecordTag {
    uint32_t type;     // kRecProxy or kRecDraw
    uint32_t payload;  // payload bytes following this tag
};

struct ProxyMeta {
    uint64_t seq;         // monotonic capture/proxy sequence id
    double   capture_ms;  // monotonic source/capture timestamp (ms)
    uint32_t is_cut;      // 1 if hard cut detected
    uint32_t reserved;
    // Followed by grid_w * grid_h * 3 uint16_t IEEE-754 binary16 RGB values
};

struct DrawMeta {
    uint64_t draw_seq;        // proxy seq of the drawn frame t
    uint64_t aligned_seq;     // proxy seq of the frame CPU alignment ran on (typically draw_seq - 1 or -2)
    uint64_t corr_seq;        // proxy seq of the active neural correction's source frame (0 if unmatched)
    double   draw_ms;         // capture timestamp of drawn frame t (ms)
    double   aligned_ms;      // capture timestamp of aligned frame (ms)
    double   corr_ms;         // capture timestamp of correction source frame (ms)
    uint64_t step_from_seq;   // newest CPU/GPU short step available at draw time (from_seq)
    uint64_t step_to_seq;     // newest CPU/GPU short step available at draw time (to_seq)
    double   step_from_ms;
    double   step_to_ms;
    float    cpu_dx;          // global CPU alignment dx (grid2 px)
    float    cpu_dy;          // global CPU alignment dy (grid2 px)
    int32_t  catchup_steps;   // 0..2 requested catchup steps
    uint32_t flags;           // bit0=accept, bit1=ambient_only, bit2=is_cut, bit3=flow_shed
};
#pragma pack(pop)

inline uint16_t f32_to_fp16(float f) {
#if defined(__ARM_NEON) || defined(__aarch64__)
    __fp16 h = __fp16(f);
    uint16_t u = 0;
    std::memcpy(&u, &h, sizeof(u));
    return u;
#else
    uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    int32_t exp = int32_t((bits >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = bits & 0x007FFFFFu;
    if (exp <= 0) {
        if (exp < -10) return uint16_t(sign);
        mant = (mant | 0x00800000u) >> (1 - exp);
        return uint16_t(sign | ((mant + 0x00001000u) >> 13));
    }
    if (exp >= 31) return uint16_t(sign | 0x7BFFu);
    return uint16_t(sign | (uint32_t(exp) << 10) | ((mant + 0x00001000u) >> 13));
#endif
}

inline float fp16_to_f32(uint16_t h) {
#if defined(__ARM_NEON) || defined(__aarch64__)
    __fp16 f;
    std::memcpy(&f, &h, sizeof(f));
    return float(f);
#else
    const uint32_t sign = uint32_t(h & 0x8000u) << 16;
    const uint32_t exp  = (h >> 10) & 0x1Fu;
    const uint32_t mant = h & 0x03FFu;
    uint32_t bits = 0;
    if (exp == 0) {
        if (mant == 0) bits = sign;
        else {
            uint32_t m = mant;
            int e = -14;
            while ((m & 0x0400u) == 0) { m <<= 1; --e; }
            m &= 0x03FFu;
            bits = sign | (uint32_t(e + 127) << 23) | (m << 13);
        }
    } else if (exp == 31) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
#endif
}

class ClipWriter {
public:
    bool open(const std::string& path, uint32_t w, uint32_t h, uint32_t max_proxies = 1200u) {
        close();
        if (path.empty() || w < 8u || h < 8u) return false;
        ofs_.open(path, std::ios::binary | std::ios::trunc);
        if (!ofs_) return false;
        grid_w_ = w;
        grid_h_ = h;
        max_proxies_ = max_proxies;
        proxies_written_ = 0;
        draws_written_ = 0;
        FileHeader hdr{};
        std::memcpy(hdr.magic, kMagic, 8);
        hdr.version = kVersion;
        hdr.grid_w = w;
        hdr.grid_h = h;
        hdr.flags = 0u;
        hdr.reserved = 0u;
        ofs_.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
        scratch_.resize(size_t(w) * size_t(h) * 3u);
        return bool(ofs_);
    }

    bool is_open() const { return ofs_.is_open(); }
    uint32_t grid_w() const { return grid_w_; }
    uint32_t grid_h() const { return grid_h_; }
    uint64_t proxies_written() const { return proxies_written_; }
    uint64_t draws_written() const { return draws_written_; }
    bool full() const { return max_proxies_ > 0u && proxies_written_ >= max_proxies_; }

    bool write_proxy_f32(uint64_t seq, double capture_ms, const float* rgb_f32, uint32_t w, uint32_t h, bool is_cut = false) {
        if (!ofs_.is_open() || !rgb_f32 || w != grid_w_ || h != grid_h_ || full()) return false;
        const size_t n = size_t(w) * size_t(h) * 3u;
        if (scratch_.size() != n) scratch_.resize(n);
        for (size_t i = 0; i < n; ++i) scratch_[i] = f32_to_fp16(rgb_f32[i]);
        return write_proxy_fp16(seq, capture_ms, scratch_.data(), w, h, is_cut);
    }

    bool write_proxy_fp16(uint64_t seq, double capture_ms, const uint16_t* rgb_fp16, uint32_t w, uint32_t h, bool is_cut = false) {
        if (!ofs_.is_open() || !rgb_fp16 || w != grid_w_ || h != grid_h_ || full()) return false;
        const uint32_t pix_bytes = uint32_t(size_t(w) * size_t(h) * 3u * sizeof(uint16_t));
        RecordTag tag{kRecProxy, uint32_t(sizeof(ProxyMeta)) + pix_bytes};
        ProxyMeta pm{seq, capture_ms, is_cut ? 1u : 0u, 0u};
        ofs_.write(reinterpret_cast<const char*>(&tag), sizeof(tag));
        ofs_.write(reinterpret_cast<const char*>(&pm), sizeof(pm));
        ofs_.write(reinterpret_cast<const char*>(rgb_fp16), std::streamsize(pix_bytes));
        ++proxies_written_;
        return bool(ofs_);
    }

    bool write_draw(const DrawMeta& dm) {
        if (!ofs_.is_open() || full()) return false;
        RecordTag tag{kRecDraw, uint32_t(sizeof(DrawMeta))};
        ofs_.write(reinterpret_cast<const char*>(&tag), sizeof(tag));
        ofs_.write(reinterpret_cast<const char*>(&dm), sizeof(dm));
        ++draws_written_;
        return bool(ofs_);
    }

    void close() {
        if (ofs_.is_open()) {
            ofs_.flush();
            ofs_.close();
        }
        grid_w_ = grid_h_ = 0;
    }

    ~ClipWriter() { close(); }

private:
    std::ofstream ofs_;
    uint32_t grid_w_ = 0, grid_h_ = 0, max_proxies_ = 1200u;
    uint64_t proxies_written_ = 0, draws_written_ = 0;
    std::vector<uint16_t> scratch_;
};

struct LoadedProxy {
    ProxyMeta meta{};
    std::vector<uint16_t> rgb16; // grid_w * grid_h * 3
    std::vector<float> to_f32() const {
        std::vector<float> out(rgb16.size());
        for (size_t i = 0; i < rgb16.size(); ++i) out[i] = fp16_to_f32(rgb16[i]);
        return out;
    }
};

struct LoadedClip {
    uint32_t grid_w = 0, grid_h = 0, flags = 0;
    std::vector<LoadedProxy> proxies;
    std::vector<DrawMeta> draws;
    std::unordered_map<uint64_t, size_t> seq_to_proxy;

    bool load(const std::string& path) {
        proxies.clear();
        draws.clear();
        seq_to_proxy.clear();
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs) return false;
        FileHeader hdr{};
        if (!ifs.read(reinterpret_cast<char*>(&hdr), sizeof(hdr))) return false;
        if (std::memcmp(hdr.magic, kMagic, 8) != 0 || hdr.version != kVersion) return false;
        if (hdr.grid_w < 8u || hdr.grid_h < 8u || hdr.grid_w > 4096u || hdr.grid_h > 4096u) return false;
        grid_w = hdr.grid_w;
        grid_h = hdr.grid_h;
        flags = hdr.flags;
        const size_t pix_elems = size_t(grid_w) * size_t(grid_h) * 3u;
        const uint32_t expect_proxy_bytes = uint32_t(sizeof(ProxyMeta) + pix_elems * sizeof(uint16_t));

        RecordTag tag{};
        while (ifs.read(reinterpret_cast<char*>(&tag), sizeof(tag))) {
            if (tag.type == kRecProxy && tag.payload == expect_proxy_bytes) {
                LoadedProxy lp{};
                lp.rgb16.resize(pix_elems);
                if (!ifs.read(reinterpret_cast<char*>(&lp.meta), sizeof(ProxyMeta))) break;
                if (!ifs.read(reinterpret_cast<char*>(lp.rgb16.data()), std::streamsize(pix_elems * sizeof(uint16_t)))) break;
                seq_to_proxy[lp.meta.seq] = proxies.size();
                proxies.push_back(std::move(lp));
            } else if (tag.type == kRecDraw && tag.payload == sizeof(DrawMeta)) {
                DrawMeta dm{};
                if (!ifs.read(reinterpret_cast<char*>(&dm), sizeof(DrawMeta))) break;
                draws.push_back(dm);
            } else {
                ifs.seekg(std::streamoff(tag.payload), std::ios::cur);
                if (!ifs) break;
            }
        }
        return !proxies.empty();
    }

    const LoadedProxy* find_proxy(uint64_t seq) const {
        auto it = seq_to_proxy.find(seq);
        return (it != seq_to_proxy.end()) ? &proxies[it->second] : nullptr;
    }

    // Fallback timestamp match (nearest proxy within 2.5 ms) if corr_seq wasn't recorded directly.
    const LoadedProxy* find_proxy_by_time(double capture_ms, double tol_ms = 2.5) const {
        const LoadedProxy* best = nullptr;
        double best_d = tol_ms;
        for (const auto& p : proxies) {
            const double d = std::fabs(p.meta.capture_ms - capture_ms);
            if (d <= best_d) {
                best_d = d;
                best = &p;
            }
        }
        return best;
    }
};

} // namespace hexen::motion_clip
