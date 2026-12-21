#pragma once

// Modular Windows-native helpers for HexEn overlay features:
//   #1 WIC lossless matched Before / After / Split PNG snapshot trio
//   #2 Per-app / per-game remembered profiles (exe resolver + JSON schema)
//   #5 Auto-cadence preset governor (1x / 2x ladder hysteresis)
//   #8 Zero-overhead native PDH Hexagon V81 NPU / SoC power meter (polled ONLY while panel is visible)

#include <windows.h>
#include <wincodec.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <powerbase.h>
#include <wrl/client.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "json.hpp"
#include "overlay_idle.hpp"
#include "hwinfo_power.hpp"
#include "unified_overlay_panel.hpp"
#include "overlay_post_view.hpp"

namespace overlay_extras {

namespace fs = std::filesystem;
using Json = nlohmann::json;
using Microsoft::WRL::ComPtr;

// -----------------------------------------------------------------------------
// Feature #1: Built-in Windows WIC Lossless PNG Trio Writer & Decoder
// -----------------------------------------------------------------------------
inline bool write_bgra_png_wic(const fs::path& out_path, const uint8_t* bgra,
                               int w, int h, int pitch, bool force_opaque_alpha = true) {
    if (!bgra || w <= 0 || h <= 0 || pitch < w * 4) return false;
    if (out_path.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(out_path.parent_path(), ec);
    }
    const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool did_co_init = SUCCEEDED(co_hr);
    auto cleanup = [&]() {
        if (did_co_init) CoUninitialize();
    };

    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(factory.GetAddressOf())))) {
        cleanup();
        return false;
    }
    ComPtr<IWICStream> stream;
    if (FAILED(factory->CreateStream(stream.GetAddressOf())) ||
        FAILED(stream->InitializeFromFilename(out_path.wstring().c_str(), GENERIC_WRITE))) {
        cleanup();
        return false;
    }
    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.GetAddressOf())) ||
        FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))) {
        cleanup();
        return false;
    }
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(encoder->CreateNewFrame(frame.GetAddressOf(), nullptr)) ||
        FAILED(frame->Initialize(nullptr)) ||
        FAILED(frame->SetSize(UINT(w), UINT(h)))) {
        cleanup();
        return false;
    }
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&fmt))) {
        cleanup();
        return false;
    }

    const int tight_pitch = w * 4;
    std::vector<uint8_t> packed(size_t(h) * size_t(tight_pitch));
    for (int y = 0; y < h; ++y) {
        const uint8_t* sr = bgra + size_t(y) * size_t(pitch);
        uint8_t* dr = packed.data() + size_t(y) * size_t(tight_pitch);
        if (force_opaque_alpha) {
            OverlayPostView::copy_raw_opaque_span(sr, dr, 0, w);
        } else {
            std::memcpy(dr, sr, size_t(tight_pitch));
        }
    }
    const bool ok =
        SUCCEEDED(frame->WritePixels(UINT(h), UINT(tight_pitch), UINT(packed.size()), packed.data())) &&
        SUCCEEDED(frame->Commit()) &&
        SUCCEEDED(encoder->Commit());
    frame.Reset();
    encoder.Reset();
    stream.Reset();
    factory.Reset();
    cleanup();
    return ok;
}

inline bool save_matched_png_trio(const fs::path& dir, const std::string& stem,
                                  const uint8_t* raw_bgra, int raw_pitch,
                                  const uint8_t* enh_bgra, int enh_pitch,
                                  int w, int h,
                                  fs::path& out_raw_path, fs::path& out_enh_path, fs::path& out_split_path) {
    if (!raw_bgra || !enh_bgra || w <= 0 || h <= 0) return false;
    out_raw_path = dir / (stem + "_raw.png");
    out_enh_path = dir / (stem + "_enhanced.png");
    out_split_path = dir / (stem + "_split.png");

    const int tight_pitch = w * 4;
    const int sx = w / 2;
    std::vector<uint8_t> split_buf(size_t(h) * size_t(tight_pitch));
    for (int y = 0; y < h; ++y) {
        const uint8_t* sr = raw_bgra + size_t(y) * size_t(raw_pitch);
        const uint8_t* er = enh_bgra + size_t(y) * size_t(enh_pitch);
        uint8_t* dr = split_buf.data() + size_t(y) * size_t(tight_pitch);
        OverlayPostView::copy_raw_opaque_span(sr, dr, 0, sx);
        OverlayPostView::copy_raw_opaque_span(er, dr, sx, w);
        uint32_t* d32 = reinterpret_cast<uint32_t*>(dr);
        if (sx - 1 >= 0) d32[sx - 1] = 0xFF141820u;
        if (sx < w)      d32[sx]     = 0xFF52DAFFu;
    }

    const bool ok1 = write_bgra_png_wic(out_raw_path, raw_bgra, w, h, raw_pitch, true);
    const bool ok2 = write_bgra_png_wic(out_enh_path, enh_bgra, w, h, enh_pitch, true);
    const bool ok3 = write_bgra_png_wic(out_split_path, split_buf.data(), w, h, tight_pitch, false);
    return ok1 && ok2 && ok3;
}

inline bool load_png_bgra_wic(const fs::path& path, int& out_w, int& out_h, std::vector<uint8_t>& out_bgra) {
    out_w = 0;
    out_h = 0;
    out_bgra.clear();
    const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool did_co_init = SUCCEEDED(co_hr);
    auto cleanup = [&]() {
        if (did_co_init) CoUninitialize();
    };

    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(factory.GetAddressOf())))) {
        cleanup();
        return false;
    }
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromFilename(path.wstring().c_str(), nullptr, GENERIC_READ,
                                                  WICDecodeMetadataCacheOnLoad, decoder.GetAddressOf()))) {
        cleanup();
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.GetAddressOf()))) {
        cleanup();
        return false;
    }
    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0) {
        cleanup();
        return false;
    }
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(factory->CreateFormatConverter(conv.GetAddressOf())) ||
        FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        cleanup();
        return false;
    }
    const UINT stride = w * 4;
    out_bgra.resize(size_t(h) * size_t(stride));
    const bool ok = SUCCEEDED(conv->CopyPixels(nullptr, stride, UINT(out_bgra.size()), out_bgra.data()));
    conv.Reset();
    frame.Reset();
    decoder.Reset();
    factory.Reset();
    cleanup();
    if (!ok) {
        out_bgra.clear();
        return false;
    }
    out_w = int(w);
    out_h = int(h);
    return true;
}

// -----------------------------------------------------------------------------
// Feature #8: Windows Energy Meter with optional read-only HWiNFO fallback
// Polled strictly on visible panel 1 Hz timer ticks -> 0 wakeups/CPU when hidden!
// -----------------------------------------------------------------------------
// Whole-device battery draw is separate from the NPU/SoC counters. The Windows
// Rate field is signed despite the DWORD declaration in some SDKs.
inline int64_t discharge_mw(const SYSTEM_BATTERY_STATE& s) {
    const LONG rate = static_cast<LONG>(s.Rate);
    if (!s.BatteryPresent || s.AcOnLine || s.Charging || !s.Discharging ||
        rate >= 0 || rate == LONG_MIN || rate == -1) return 0;
    return -int64_t(rate);
}

inline void sample_battery(Json& sample) {
    SYSTEM_BATTERY_STATE s{};
    const auto status = CallNtPowerInformation(SystemBatteryState, nullptr, 0, &s, sizeof(s));
    sample["battery_status_code"] = status;
    if (status != 0) return;
    sample["ac"] = bool(s.AcOnLine);
    sample["battery_present"] = bool(s.BatteryPresent);
    sample["discharging"] = bool(s.Discharging);
    if (const auto mw = discharge_mw(s)) {
        sample["power_mw"]["BATTERY"] = mw;
        sample["rail_source"]["BATTERY"] = "Windows battery discharge";
    }
}

class NpuPowerMeter {
public:
    explicit NpuPowerMeter(bool session = false) : session_(session) {}
    ~NpuPowerMeter() { close(); }

    void close() {
        std::lock_guard<std::mutex> lk(mu_);
        reset_query();
        last_npu_w_ = last_soc_w_ = last_system_w_ = -1;
        last_gpu_w_ = last_mem_w_ = last_infra_w_ = last_cpu0_w_ = last_cpu1_w_ = last_cpu2_w_ = -1;
        last_sample_ms_ = retry_after_ms_ = retry_hw_ms_ = 0;
        hw_ = {};
        source_mask_ = 0;
    }

    DWORD status() const {
        std::lock_guard<std::mutex> lk(mu_);
        return status_;
    }

    bool sample(double now, double& npu, double& soc, bool force = false) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!force && last_sample_ms_ > 0 && now - last_sample_ms_ < 950) {
            npu = last_npu_w_;
            soc = last_soc_w_;
            return npu >= 0 || soc >= 0;
        }
        // Never publish the last successful sample after a failed query.
        last_sample_ms_ = now;
        npu = soc = last_npu_w_ = last_soc_w_ = last_system_w_ = -1;
        last_gpu_w_ = last_mem_w_ = last_infra_w_ = last_cpu0_w_ = last_cpu1_w_ = last_cpu2_w_ = -1;
        ++poll_count_;
        sample_pdh(now, npu, soc, force);
        source_mask_ = 0;
        if (force || ((npu<0 || soc<0) && now>=retry_hw_ms_)) {
            hw_ = hexen_hwinfo::read();
            retry_hw_ms_ = hw_.error==ERROR_FILE_NOT_FOUND ? now+10000 : 0;
            auto hn = hexen_hwinfo::select(hw_,true,hexen_hwinfo::override_id(true));
            auto hs = hexen_hwinfo::select(hw_,false,hexen_hwinfo::override_id(false));
            if (hn && hn != hs && npu<0) { npu=hn->watts; source_mask_|=1; }
            if (hs && hn != hs && soc<0) { soc=hs->watts; source_mask_|=2; }
        }
        last_npu_w_ = npu;
        last_soc_w_ = soc;
        return npu>=0 || soc>=0;
    }

    int hwinfo_sources() const {
        std::lock_guard<std::mutex> lk(mu_);
        return source_mask_;
    }

    Json benchmark_sample(int64_t now) const {
        std::lock_guard<std::mutex> lk(mu_);
        Json sample = {{"ts",now},{"power_mw",Json::object()}};
        auto add = [&](const char* rail, int bit, double watts) {
            if (watts < 0) return;
            sample["power_mw"][rail] = watts * 1000.0;
            sample["rail_source"][rail] = source_mask_&bit ? "HWiNFO" : "Windows PDH";
            if (source_mask_&bit) sample["rail_ts"][rail] = hw_.poll_seconds * 1000;
        };
        add("NPU",1,last_npu_w_);
        add("SOC",2,last_soc_w_);
        if (session_) {
            add("SYSTEM", 0, last_system_w_);
            add("GPU", 0, last_gpu_w_);
            add("MEMORY", 0, last_mem_w_);
            add("INFRA", 0, last_infra_w_);
            add("CPU_CLUSTER_0", 0, last_cpu0_w_);
            add("CPU_CLUSTER_1", 0, last_cpu1_w_);
            add("CPU_CLUSTER_2", 0, last_cpu2_w_);
            sample["rail_units"] = "mW";
            sample_battery(sample);
        }
        return sample;
    }

    Json diagnostics() const {
        std::lock_guard<std::mutex> lk(mu_);
        Json readings=Json::array();
        for (const auto& r : hw_.power)
            readings.push_back({{"id",r.id},{"group",r.group},{"label",r.label},{"watts",r.watts}});
        auto rail = [&](double watts,int bit) {
            if (watts<0) return Json(nullptr);
            return Json{{"watts",watts},{"source",source_mask_&bit ? "HWiNFO" : "Windows PDH"}};
        };
        Json out = {{"npu",rail(last_npu_w_,1)},{"soc",rail(last_soc_w_,2)},
                    {"pdh_status",status_},{"hwinfo_status",hw_.status},{"hwinfo_error",hw_.error},
                    {"hwinfo_readings",readings}};
        if (session_) {
            out["system"] = rail(last_system_w_, 0);
            Json battery = Json::object();
            sample_battery(battery);
            out["battery_status_code"] = battery["battery_status_code"];
            out["battery_discharge_w"] = nullptr;
            if (battery.contains("power_mw"))
                out["battery_discharge_w"] = battery["power_mw"]["BATTERY"].get<double>() / 1000.0;
        }
        SYSTEM_POWER_STATUS ps{};
        if (GetSystemPowerStatus(&ps)) {
            if (ps.ACLineStatus<=1) out["ac"]=bool(ps.ACLineStatus);
            if (ps.BatteryLifePercent<=100) out["battery_percent"]=ps.BatteryLifePercent;
        }
        return out;
    }

private:
    bool session_;
    double last_system_w_ = -1;
    int source_mask_ = 0;
    double retry_hw_ms_ = 0;
    hexen_hwinfo::Snapshot hw_;
    bool sample_pdh(double now, double& npu, double& soc, bool force) {
        if (!query_) {
            if (!force && now < retry_after_ms_) return false;
            status_ = PdhOpenQueryW(nullptr, 0, &query_);
            if (status_ != ERROR_SUCCESS || !query_) {
                retry_after_ms_ = now + 30000;
                return false;
            }
            auto add = [&](const wchar_t* path, PDH_HCOUNTER& counter) {
                const auto err = PdhAddEnglishCounterW(query_, path, 0, &counter);
                if (err == ERROR_SUCCESS) return;
                status_ = err;
                // On English installations the literal path may work even
                // when the English-to-localized name lookup is unavailable.
                if (PdhAddCounterW(query_, path, 0, &counter) != ERROR_SUCCESS) counter = nullptr;
            };
            add(L"\\Energy Meter(NPU)\\Power", c_npu_);
            add(L"\\Energy Meter(SOC)\\Power", c_soc_);
            if (session_) {
                add(L"\\Energy Meter(SYSTEM)\\Power", c_system_);
                add(L"\\Energy Meter(GPU)\\Power", c_gpu_);
                add(L"\\Energy Meter(MEMORY)\\Power", c_mem_);
                add(L"\\Energy Meter(INFRA)\\Power", c_infra_);
                add(L"\\Energy Meter(CPU_CLUSTER_0)\\Power", c_cpu0_);
                add(L"\\Energy Meter(CPU_CLUSTER_1)\\Power", c_cpu1_);
                add(L"\\Energy Meter(CPU_CLUSTER_2)\\Power", c_cpu2_);
            }
        }
        const auto collected = PdhCollectQueryData(query_);
        if (collected != ERROR_SUCCESS || (!c_npu_ && !c_soc_ && !c_system_)) {
            if (status_ == ERROR_SUCCESS) status_ = collected;
            reset_query();
            retry_after_ms_ = now + 30000;
            return false;
        }
        if (!primed_) {
            primed_ = true;
            return false;
        }
        status_ = ERROR_SUCCESS;
        auto watts = [&](PDH_HCOUNTER counter) {
            if (!counter) return -1.0;
            PDH_FMT_COUNTERVALUE value{};
            const auto err = PdhGetFormattedCounterValue(counter, PDH_FMT_DOUBLE, nullptr, &value);
            if (err == ERROR_SUCCESS &&
                (value.CStatus == PDH_CSTATUS_VALID_DATA || value.CStatus == PDH_CSTATUS_NEW_DATA) &&
                std::isfinite(value.doubleValue) && value.doubleValue >= 0)
                return value.doubleValue * 0.001;
            status_ = err == ERROR_SUCCESS ? value.CStatus : DWORD(err);
            return -1.0;
        };
        npu = watts(c_npu_);
        soc = watts(c_soc_);
        if (session_) {
            last_system_w_ = watts(c_system_);
            last_gpu_w_ = watts(c_gpu_);
            last_mem_w_ = watts(c_mem_);
            last_infra_w_ = watts(c_infra_);
            last_cpu0_w_ = watts(c_cpu0_);
            last_cpu1_w_ = watts(c_cpu1_);
            last_cpu2_w_ = watts(c_cpu2_);
        }
        if (npu >= 0 || soc >= 0 || last_system_w_ >= 0) return true;
        reset_query();
        retry_after_ms_ = now + 30000;
        return false;
    }

public:
    uint64_t poll_count() const {
        std::lock_guard<std::mutex> lk(mu_);
        return poll_count_;
    }

private:
    mutable std::mutex mu_;
    PDH_HQUERY query_ = nullptr;
    PDH_HCOUNTER c_npu_ = nullptr;
    PDH_HCOUNTER c_soc_ = nullptr;
    PDH_HCOUNTER c_system_ = nullptr;
    PDH_HCOUNTER c_gpu_ = nullptr, c_mem_ = nullptr, c_infra_ = nullptr, c_cpu0_ = nullptr, c_cpu1_ = nullptr, c_cpu2_ = nullptr;
    void reset_query() {
        if (query_) PdhCloseQuery(query_);
        query_ = nullptr;
        c_npu_ = c_soc_ = c_system_ = c_gpu_ = c_mem_ = c_infra_ = c_cpu0_ = c_cpu1_ = c_cpu2_ = nullptr;
        primed_ = false;
    }
    DWORD status_ = ERROR_SUCCESS;
    double retry_after_ms_ = 0;
    bool primed_ = false;
    double last_sample_ms_ = 0.0;
    double last_npu_w_ = -1.0;
    double last_soc_w_ = -1.0;
    double last_gpu_w_ = -1.0, last_mem_w_ = -1.0, last_infra_w_ = -1.0, last_cpu0_w_ = -1.0, last_cpu1_w_ = -1.0, last_cpu2_w_ = -1.0;
    uint64_t poll_count_ = 0;
};

// -----------------------------------------------------------------------------
// Feature #5: Auto-Cadence Preset Governor (Hysteresis-guarded 1x / 2x ladder stepper)
// -----------------------------------------------------------------------------
class AutoPresetGovernor {
public:
    void reset() {
        last_step_ms_ = 0.0;
        last_eval_ms_ = 0.0;
        up_streak_ = 0;
        down_streak_ = 0;
    }

    // Returns new preset index if a step should happen, or -1 if staying on cur_idx.
    int evaluate(const std::vector<unified_panel::LadderPreset>& presets,
                 int cur_idx, bool is_sync,
                 double rolling_npu_ms, double rolling_total_ms,
                 double now_ms_val, bool ignore_time_gate = false) {
        if (presets.size() < 2 || cur_idx < 0 || cur_idx >= int(presets.size())) return -1;
        if (presets[size_t(cur_idx)].is_tile_ref) return -1;
        if (rolling_npu_ms <= 0.1) return -1;
        if (!ignore_time_gate) {
            if (last_eval_ms_ > 0.0 && (now_ms_val - last_eval_ms_) < 1500.0) return -1;
            last_eval_ms_ = now_ms_val;
            if (last_step_ms_ > 0.0 && (now_ms_val - last_step_ms_) < 3000.0) return -1;
        }

        const bool want_2x = presets[size_t(cur_idx)].is_2x;
        std::vector<int> ladder;
        ladder.reserve(presets.size());
        for (int i = 0; i < int(presets.size()); ++i) {
            if (presets[size_t(i)].is_2x == want_2x && !presets[size_t(i)].is_tile_ref) ladder.push_back(i);
        }
        if (ladder.size() < 2) return -1;
        std::stable_sort(ladder.begin(), ladder.end(), [&](int a, int b) {
            const double ga = presets[size_t(a)].gop;
            const double gb = presets[size_t(b)].gop;
            if (ga > 0.0 && gb > 0.0 && std::fabs(ga - gb) > 1e-3) return ga < gb;
            return a < b;
        });

        int pos = -1;
        for (int k = 0; k < int(ladder.size()); ++k) {
            if (ladder[size_t(k)] == cur_idx) { pos = k; break; }
        }
        if (pos < 0) return -1;

        const bool overloaded = is_sync ? (rolling_total_ms > 16.5) : (rolling_npu_ms > 18.2);
        if (overloaded) {
            up_streak_ = 0;
            if (pos > 0 && (++down_streak_ >= 1)) {
                down_streak_ = 0;
                last_step_ms_ = now_ms_val;
                return ladder[size_t(pos - 1)];
            }
            return -1;
        }
        down_streak_ = 0;

        if (pos + 1 < int(ladder.size())) {
            const int nxt_idx = ladder[size_t(pos + 1)];
            const double g_cur = presets[size_t(cur_idx)].gop;
            const double g_nxt = presets[size_t(nxt_idx)].gop;
            const double ratio = (g_cur > 0.0 && g_nxt > 0.0) ? (g_nxt / g_cur) : 1.35;
            const double proj_npu = rolling_npu_ms * ratio;
            const double host_overhead = std::max(0.0, rolling_total_ms - rolling_npu_ms);
            const bool has_headroom = is_sync ? ((host_overhead + proj_npu) <= 13.8) : (proj_npu <= 15.0);
            if (has_headroom) {
                if (++up_streak_ >= 2) {
                    up_streak_ = 0;
                    last_step_ms_ = now_ms_val;
                    return nxt_idx;
                }
            } else {
                up_streak_ = 0;
            }
        } else {
            up_streak_ = 0;
        }
        return -1;
    }

private:
    double last_step_ms_ = 0.0;
    double last_eval_ms_ = 0.0;
    int up_streak_ = 0;
    int down_streak_ = 0;
};

// -----------------------------------------------------------------------------
// Feature #2: Per-Game / Per-App Remembered Profiles
// -----------------------------------------------------------------------------
inline Json image_json(ImageTuning t) {
    return {{"version",1}, {"lighting",t.lighting}, {"color",t.color},
            {"detail",t.detail}, {"highlights",t.highlights}};
}

inline ImageTuning read_image(const Json& j) {
    if (!j.contains("image") || !j["image"].is_object()) return {};
    const auto& v = j["image"];
    auto pct = [&](const char* key, int fallback, int limit=150) {
        auto i = v.find(key);
        return uint8_t(i == v.end() || !i->is_number_integer() ? fallback :
            std::clamp(i->get<int>(), 0, limit));
    };
    return {pct("lighting",100), pct("color",100), pct("detail",100), pct("highlights",0,100)};
}

inline Json foveation_json(foveated::Settings s) {
    return {{"enabled",s.enabled},{"single",foveated::name(s.single)},{"pair",foveated::name(s.pair)},{"width",s.width},{"height",s.height},{"x",s.x},{"y",s.y}};
}
inline foveated::Settings read_foveation(const Json& j) {
    foveated::Settings s;
    if (!j.contains("foveation") || !j["foveation"].is_object()) return s;
    const auto& f=j["foveation"];
    if (f.contains("single") && f["single"].is_string())
        for (unsigned i=0;i<std::size(foveated::single_names);++i)
            if (f["single"]==foveated::single_names[i]) s.single=static_cast<foveated::Single>(i);
    if (f.contains("pair") && f["pair"].is_string())
        for (unsigned i=0;i<std::size(foveated::policies);++i)
            if (f["pair"]==foveated::policies[i]) s.pair=static_cast<foveated::Pair>(i);
    s.enabled=f.contains("enabled") && f["enabled"].is_boolean() && f["enabled"].get<bool>();
    auto read=[&](const char* key,int fallback) {
        auto it=f.find(key);
        return it!=f.end() && it->is_number_integer() ?
            int(std::clamp(it->get<double>(),-100.,100.)) : fallback;
    };
    s.width=std::clamp(read("width",60),20,75);
    s.height=std::clamp(read("height",60),20,75);
    s.x=read("x",0);
    s.y=read("y",0);
    s.normalize();
    return s;
}

// Only the player-facing T4 switch is persistent. Research variants stay local
// to their launch, even if other controls save the current game profile.
struct HistoryPreferences {
    struct Choice { bool enabled=false; int percent=25; };
    Choice family[2]; // Preset A, Preset B
    Json to_json() const {
        Json j=Json::object();
        for(int i=0;i<2;++i)
            j[i?"b":"a"]={{"enabled",family[i].enabled},{"percent",family[i].percent}};
        return j;
    }
    static HistoryPreferences read(const Json& parent) {
        HistoryPreferences result;
        auto history=parent.find("neural_history");
        if(history==parent.end() || !history->is_object()) return result;
        for(int i=0;i<2;++i) {
            auto entry=history->find(i?"b":"a");
            if(entry==history->end() || !entry->is_object()) continue;
            const auto enabled=entry->find("enabled"), mix=entry->find("percent");
            if(enabled==entry->end() || !enabled->is_boolean() ||
               mix==entry->end() || !mix->is_number_integer()) continue;
            for(int value:{25,50,75,100})
                if(*mix==value) result.family[i]={enabled->get<bool>(),value};
        }
        return result;
    }
};

struct AppProfileEntry {
    HistoryPreferences history{};
    foveated::Settings foveation{};
    ImageTuning image{};
    bool enabled = true;
    std::string family_id;
    std::string preset_id;
    int strength_pct = 100;
    int boost_idx = 0;
    float boost = 1.0f;
    bool native_mode = false;
    bool sync_mode = false;
    int deadline_hz = -1; // Older profiles inherit the global setting.
    bool hud_guard = false;
    bool local_motion = true;
    int surface_lock = 1;      // 0=Off, 1=Balanced, 2=Strict
    int white_point_mode = 0;  // 0=Off, 1=Auto, 2=Manual
    int white_point_pct = 100; // 70..150
    int hdr_mode = 0;          // 0=Auto (tracks Windows HDR), 1=ON (16-bit scRGB), 2=OFF (8-bit SDR)
    bool auto_preset = false;

    static const char* hdr_mode_str(int m) {
        if (m == 1) return "on";
        if (m == 2) return "off";
        return "auto";
    }

    static int parse_hdr_mode_json(const Json& j) {
        auto it = j.find("hdr_mode");
        if (it == j.end()) return 0;
        if (it->is_number_integer()) return std::clamp(it->get<int>(), 0, 2);
        if (it->is_string()) {
            std::string s = it->get<std::string>();
            for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
            if (s == "on" || s == "1" || s == "true" || s == "hdr") return 1;
            if (s == "off" || s == "0" || s == "false" || s == "sdr") return 2;
        }
        return 0;
    }

    Json to_json() const {
        return Json{
            {"enabled", enabled},
            {"family_id", family_id},
            {"preset_id", preset_id},
            {"strength_pct", strength_pct},
            {"boost_idx", boost_idx},
            {"boost", boost},
            {"native_mode", native_mode},
            {"sync_mode", sync_mode},
            {"npu_deadline_hz", deadline_hz},
            {"hud_guard", hud_guard},
            {"local_motion", local_motion},
            {"surface_lock", surface_lock},
            {"white_point_mode", white_point_mode},
            {"white_point_pct", white_point_pct},
            {"hdr_mode", hdr_mode_str(hdr_mode)},
            {"neural_history", history.to_json()},
            {"image", image_json(image)},
            {"foveation", foveation_json(foveation)},
            {"auto_preset", auto_preset},
        };
    }

    static AppProfileEntry from_json(const Json& j) {
        AppProfileEntry e;
        e.image = read_image(j);
        e.foveation = read_foveation(j);
        e.enabled = j.value("enabled", true);
        e.family_id = j.value("family_id", std::string(""));
        e.preset_id = j.value("preset_id", std::string(""));
        e.strength_pct = std::clamp(j.value("strength_pct", 100), 10, 100);
        e.boost_idx = std::clamp(j.value("boost_idx", 0), 0, 3);
        e.boost = std::clamp(j.value("boost", 1.0f), 0.25f, 3.0f);
        e.native_mode = j.value("native_mode", false);
        e.sync_mode = j.value("sync_mode", false);
        e.deadline_hz = saved_deadline_hz(j.value("npu_deadline_hz", -1), -1);
        e.hud_guard = j.value("hud_guard", false);
        e.local_motion = j.value("local_motion", true);
        e.surface_lock = std::clamp(j.value("surface_lock", 1), 0, 2);
        e.white_point_mode = std::clamp(j.value("white_point_mode", 0), 0, 2);
        e.white_point_pct = std::clamp(j.value("white_point_pct", 100), 70, 150);
        e.hdr_mode = parse_hdr_mode_json(j);
        e.history = HistoryPreferences::read(j);
        e.auto_preset = j.value("auto_preset", false);
        return e;
    }
};

inline bool is_ignored_shell_exe(const std::string& exe_lower) {
    if (exe_lower.empty()) return true;
    static const char* kIgnored[] = {
        "explorer.exe",
        "shellexperiencehost.exe",
        "searchhost.exe",
        "startmenuexperiencehost.exe",
        "applicationframehost.exe",
        "dwm.exe",
        "lockapp.exe",
        "textinputhost.exe",
    };
    for (const char* s : kIgnored) {
        if (exe_lower == s) return true;
    }
    return false;
}

inline std::string resolve_hwnd_exe_lower(HWND hw, DWORD self_pid) {
    if (!hw || !IsWindow(hw)) return {};
    DWORD pid = 0;
    GetWindowThreadProcessId(hw, &pid);
    if (pid == 0 || pid == self_pid) return {};
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return {};
    wchar_t buf[512]{};
    DWORD sz = 512;
    std::string out;
    if (QueryFullProcessImageNameW(h, 0, buf, &sz) && sz > 0) {
        fs::path p(std::wstring(buf, sz));
        out = p.filename().string();
        for (char& c : out) c = char(std::tolower(static_cast<unsigned char>(c)));
    }
    CloseHandle(h);
    if (is_ignored_shell_exe(out)) return {};
    return out;
}

// -----------------------------------------------------------------------------
// Windows ARM64 PRISM Emulation Detection (x64 / x86 vs Native ARM64)
// -----------------------------------------------------------------------------
enum class TargetArch : int {
    Unknown = 0,
    Arm64Native = 1,
    PrismX64 = 2,
    PrismX86 = 3,
};

inline const char* target_arch_label(TargetArch a) {
    switch (a) {
        case TargetArch::Arm64Native: return "ARM64";
        case TargetArch::PrismX64:    return "PRISM x64";
        case TargetArch::PrismX86:    return "PRISM x86";
        default:                      return "";
    }
}

inline bool is_prism_arch(TargetArch a) {
    return a == TargetArch::PrismX64 || a == TargetArch::PrismX86;
}

inline TargetArch detect_pid_arch(DWORD pid) {
    if (pid == 0) return TargetArch::Unknown;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return TargetArch::Unknown;

    constexpr USHORT kMachineI386 = 0x014Cu;
    constexpr USHORT kMachineAmd64 = 0x8664u;
    constexpr USHORT kMachineArm64 = 0xAA64u;
    auto map_machine = [](USHORT m) -> TargetArch {
        if (m == kMachineAmd64) return TargetArch::PrismX64;
        if (m == kMachineI386) return TargetArch::PrismX86;
        if (m == kMachineArm64) return TargetArch::Arm64Native;
        return TargetArch::Unknown;
    };

    TargetArch result = TargetArch::Unknown;
    // ProcessMachineTypeInfo (9) reports the true process architecture on Windows 11 ARM64,
    // including 64-bit x64 (AMD64) games running under PRISM where IsWow64Process2 returns 0.
    struct ProcessMachineInfoCompat {
        USHORT ProcessMachine;
        USHORT Res0;
        DWORD MachineAttributes;
    };
    using GetProcInfoFn = BOOL(WINAPI*)(HANDLE, int, LPVOID, DWORD);
    static const auto pGetProcessInformation = reinterpret_cast<GetProcInfoFn>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetProcessInformation"));
    if (pGetProcessInformation) {
        ProcessMachineInfoCompat pmi{};
        if (pGetProcessInformation(h, 9 /* ProcessMachineTypeInfo */, &pmi, sizeof(pmi))) {
            result = map_machine(pmi.ProcessMachine);
        }
    }
    if (result == TargetArch::Unknown) {
        using IsWow64Process2Fn = BOOL(WINAPI*)(HANDLE, USHORT*, USHORT*);
        static const auto pIsWow64Process2 = reinterpret_cast<IsWow64Process2Fn>(
            GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "IsWow64Process2"));
        USHORT proc_m = 0, native_m = 0;
        if (pIsWow64Process2 && pIsWow64Process2(h, &proc_m, &native_m)) {
            if (proc_m != 0) result = map_machine(proc_m);
            else result = map_machine(native_m);
        }
    }
    CloseHandle(h);
    return result;
}

inline TargetArch detect_hwnd_arch(HWND hw, DWORD self_pid) {
    if (!hw || !IsWindow(hw)) return TargetArch::Unknown;
    DWORD pid = 0;
    GetWindowThreadProcessId(hw, &pid);
    if (pid == 0 || pid == self_pid) return TargetArch::Unknown;
    if (resolve_hwnd_exe_lower(hw, self_pid).empty()) return TargetArch::Unknown;
    return detect_pid_arch(pid);
}

// -----------------------------------------------------------------------------
// Thermally Aware SoC & Hexagon V81 Pacing Governor
// -----------------------------------------------------------------------------
enum class ThermalState : int {
    Cool = 0,
    Warm = 1,
    Hot = 2,
};

inline const char* thermal_state_label(ThermalState s) {
    switch (s) {
        case ThermalState::Warm: return "Warm";
        case ThermalState::Hot:  return "Hot";
        default:                 return "Cool";
    }
}

struct ThermalPacingDecision {
    ThermalState state = ThermalState::Cool;
    bool want_share_cpu = false;
    bool want_duty_cycle = true;
    double cap_npu_hz = 0.0;      // 0 = uncapped
    int recommended_poll_us = -1; // -1 = keep preset/default polling
};

struct ThermalPacingGovernor {
    ThermalState state = ThermalState::Cool;
    double last_transition_ms = -1e9;
    int tracked_preset = -1;
    int baseline_samples = 0;
    double cold_qnn_ms = 0.0;
    double ema_qnn_ms = 0.0;
    int hot_streak = 0;
    int cool_streak = 0;
    bool duty_regressed = false;

    void reset(int preset_idx = -1) {
        tracked_preset = preset_idx;
        baseline_samples = 0;
        cold_qnn_ms = 0.0;
        ema_qnn_ms = 0.0;
        hot_streak = 0;
        cool_streak = 0;
        duty_regressed = false;
        state = ThermalState::Cool;
        last_transition_ms = -1e9;
    }

    void observe_qnn(int preset_idx, double qnn_ms) {
        if (preset_idx != tracked_preset) {
            tracked_preset = preset_idx;
            baseline_samples = 0;
            cold_qnn_ms = 0.0;
            ema_qnn_ms = 0.0;
            hot_streak = 0;
            cool_streak = 0;
            duty_regressed = false;
        }
        if (qnn_ms <= 0.1) return;
        if (baseline_samples < 12) {
            ++baseline_samples;
            if (cold_qnn_ms <= 0.0 || qnn_ms < cold_qnn_ms) cold_qnn_ms = qnn_ms;
            ema_qnn_ms = (ema_qnn_ms <= 0.0) ? qnn_ms : (0.75 * ema_qnn_ms + 0.25 * qnn_ms);
        } else {
            ema_qnn_ms = 0.85 * ema_qnn_ms + 0.15 * qnn_ms;
        }
    }

    ThermalPacingDecision evaluate(double now_ms_val, double soc_watts, int ac_status, double last_qnn_ms) {
        const bool on_battery = (ac_status == 0);
        const bool has_watts = (soc_watts > 0.5);
        const double creep = (cold_qnn_ms > 1.0 && baseline_samples >= 12) ? (ema_qnn_ms / cold_qnn_ms) : 1.0;

        // Guard against Duty-Cycle latency regressions when Cool.
        if (state == ThermalState::Cool && creep > 1.20) {
            duty_regressed = true;
        }

        const bool want_hot =
            (has_watts && (on_battery ? (soc_watts >= 28.0) : (soc_watts >= 48.0))) ||
            (creep >= 1.18);
        const bool want_warm =
            want_hot || on_battery ||
            (has_watts && soc_watts >= 37.0) ||
            (creep >= 1.10);

        const bool can_leave_hot =
            (!has_watts || soc_watts < (on_battery ? 24.0 : 43.0)) &&
            (creep < 1.10);
        const bool can_leave_warm =
            !on_battery &&
            (!has_watts || soc_watts < 33.0) &&
            (creep < 1.06);

        if (want_hot) {
            ++hot_streak;
            cool_streak = 0;
        } else {
            hot_streak = 0;
            if ((state == ThermalState::Hot && can_leave_hot) ||
                (state == ThermalState::Warm && can_leave_warm)) {
                ++cool_streak;
            } else {
                cool_streak = 0;
            }
        }

        const bool dwell_ok = (now_ms_val - last_transition_ms) >= 3000.0;
        if (dwell_ok) {
            if (state != ThermalState::Hot && hot_streak >= 2) {
                state = ThermalState::Hot;
                last_transition_ms = now_ms_val;
                cool_streak = 0;
            } else if (state == ThermalState::Cool && want_warm) {
                state = ThermalState::Warm;
                last_transition_ms = now_ms_val;
                cool_streak = 0;
            } else if (state == ThermalState::Hot && cool_streak >= 2) {
                state = ThermalState::Warm;
                last_transition_ms = now_ms_val;
                cool_streak = 0;
            } else if (state == ThermalState::Warm && cool_streak >= 2) {
                state = ThermalState::Cool;
                last_transition_ms = now_ms_val;
                cool_streak = 0;
            }
        }

        ThermalPacingDecision d;
        d.state = state;
        if (state == ThermalState::Hot) {
            d.want_share_cpu = true;
            d.want_duty_cycle = true;
            d.cap_npu_hz = 45.0;
            d.recommended_poll_us = 0;
        } else if (state == ThermalState::Warm) {
            d.want_share_cpu = true;
            d.want_duty_cycle = true;
            d.cap_npu_hz = 60.0;
            d.recommended_poll_us = 250;
        } else {
            d.want_share_cpu = false;
            d.want_duty_cycle = !duty_regressed && (last_qnn_ms > 0.1 && last_qnn_ms <= 17.5);
            d.cap_npu_hz = 0.0;
            d.recommended_poll_us = -1;
        }
        return d;
    }
};

// -----------------------------------------------------------------------------
// NEON-Vectorized Strided BGRA Signature Scan (Stillness & Micro-Activity Gate)
// -----------------------------------------------------------------------------
inline void scan_strided_bgra_signature_neon(
    const uint8_t* src_ptr, int src_pitch, int cw, int ch, int step_x, int step_y,
    uint8_t* cur_sig_rgb, const uint8_t* prev_sig_rgb, bool compare_prev,
    size_t& out_changed_samples, int& out_max_diff) {
    out_changed_samples = 0;
    out_max_diff = 0;
    if (!src_ptr || !cur_sig_rgb || cw <= 0 || ch <= 0 || step_x <= 0 || step_y <= 0) return;

    const size_t sig_nx = size_t((cw + step_x - 1) / step_x);
    const size_t row_bytes = sig_nx * 3;
    uint8_t* dst = cur_sig_rgb;
    const uint8_t* prev = prev_sig_rgb;

    const uint8x16_t v_thresh = vdupq_n_u8(3);
    uint8x16_t v_max_all = vdupq_n_u8(0);
    size_t changed = 0;

    for (int y = 0; y < ch; y += step_y) {
        const uint8_t* row = src_ptr + size_t(y) * size_t(src_pitch);
        uint8_t* out_row = dst;
        for (int x = 0; x < cw; x += step_x) {
            const int o = x * 4;
            out_row[0] = row[o + 0];
            out_row[1] = row[o + 1];
            out_row[2] = row[o + 2];
            out_row += 3;
        }
        if (compare_prev && prev) {
            // Vectorized 16-byte scan: skip sample-by-sample counting on static chunks.
            size_t b = 0;
            // Process in 48-byte (16-RGB-sample) blocks so sample boundaries stay aligned.
            for (; b + 48 <= row_bytes; b += 48) {
                const uint8x16_t d0 = vabdq_u8(vld1q_u8(dst + b + 0), vld1q_u8(prev + b + 0));
                const uint8x16_t d1 = vabdq_u8(vld1q_u8(dst + b + 16), vld1q_u8(prev + b + 16));
                const uint8x16_t d2 = vabdq_u8(vld1q_u8(dst + b + 32), vld1q_u8(prev + b + 32));
                const uint8x16_t m01 = vmaxq_u8(d0, d1);
                const uint8x16_t m = vmaxq_u8(m01, d2);
                v_max_all = vmaxq_u8(v_max_all, m);
                if (vmaxvq_u8(vcgtq_u8(m, v_thresh)) != 0) {
                    for (size_t k = b; k < b + 48; k += 3) {
                        const int c0 = std::abs(int(dst[k + 0]) - int(prev[k + 0]));
                        const int c1 = std::abs(int(dst[k + 1]) - int(prev[k + 1]));
                        const int c2 = std::abs(int(dst[k + 2]) - int(prev[k + 2]));
                        if (std::max({c0, c1, c2}) > 3) ++changed;
                    }
                }
            }
            for (; b + 3 <= row_bytes; b += 3) {
                const int c0 = std::abs(int(dst[b + 0]) - int(prev[b + 0]));
                const int c1 = std::abs(int(dst[b + 1]) - int(prev[b + 1]));
                const int c2 = std::abs(int(dst[b + 2]) - int(prev[b + 2]));
                const int mx = std::max({c0, c1, c2});
                if (mx > out_max_diff) out_max_diff = mx;
                if (mx > 3) ++changed;
            }
        }
        dst += row_bytes;
        if (prev) prev += row_bytes;
    }
    if (compare_prev && prev_sig_rgb) {
        const int vec_max = int(vmaxvq_u8(v_max_all));
        if (vec_max > out_max_diff) out_max_diff = vec_max;
    }
    out_changed_samples = changed;
}

// -----------------------------------------------------------------------------
// Elastic Sync Controller (Bounded Micro-Deadline Zero-Lag Handoff)
// -----------------------------------------------------------------------------
struct ElasticSyncController {
    double last_capture_ms = 0.0;
    double source_period_ema_ms = 0.0;
    double npu_work_ema_ms = 0.0;
    double comp_ema_ms = 1.2;
    int tracked_preset = -1;
    int fit_streak = 0;
    int consecutive_misses = 0;
    int cooldown_frames = 0;

    void reset(int preset_idx = -1) {
        last_capture_ms = 0.0;
        source_period_ema_ms = 0.0;
        npu_work_ema_ms = 0.0;
        comp_ema_ms = 1.2;
        tracked_preset = preset_idx;
        fit_streak = 0;
        consecutive_misses = 0;
        cooldown_frames = 0;
    }

    void observe_capture(double now_ms_val) {
        if (last_capture_ms > 0.0) {
            const double dt = now_ms_val - last_capture_ms;
            if (dt >= 5.0 && dt <= 65.0) {
                source_period_ema_ms = (source_period_ema_ms <= 0.0)
                    ? dt : (0.80 * source_period_ema_ms + 0.20 * dt);
            } else if (dt > 120.0) {
                source_period_ema_ms = 0.0;
            }
        }
        last_capture_ms = now_ms_val;
        if (cooldown_frames > 0) --cooldown_frames;
    }

    void observe_work(int preset_idx, double work_ms, double comp_ms) {
        if (preset_idx != tracked_preset) {
            tracked_preset = preset_idx;
            npu_work_ema_ms = 0.0;
            fit_streak = 0;
            consecutive_misses = 0;
            cooldown_frames = 0;
        }
        if (work_ms > 0.5 && work_ms < 120.0) {
            npu_work_ema_ms = (npu_work_ema_ms <= 0.0)
                ? work_ms : (0.75 * npu_work_ema_ms + 0.25 * work_ms);
        }
        if (comp_ms > 0.05 && comp_ms < 25.0) {
            comp_ema_ms = 0.80 * comp_ema_ms + 0.20 * comp_ms;
        }
        if (source_period_ema_ms >= 6.0 && work_ms > 0.5 && work_ms < 120.0) {
            const double max_cap = (source_period_ema_ms >= 20.5) ? 16.0 : 12.2;
            const double avail = std::min(source_period_ema_ms * 0.78 - std::max(0.5, comp_ema_ms), max_cap);
            if (avail >= 2.0 && (work_ms + 2.2) <= avail) {
                fit_streak = std::min(8, fit_streak + 1);
            } else if ((work_ms + 1.5) > avail) {
                fit_streak = 0;
            }
        }
    }

    double compute_micro_deadline_ms(bool enabled, bool producer_idle, ThermalState therm, double cap_hz,
                                     double override_expected_work_ms = 0.0) const {
        const double exp_work = (override_expected_work_ms > 0.1) ? override_expected_work_ms : npu_work_ema_ms;
        if (!enabled || !producer_idle || cap_hz > 0.0 || therm == ThermalState::Hot ||
            cooldown_frames > 0 || exp_work <= 0.1 || source_period_ema_ms < 6.0) {
            return 0.0;
        }
        const double max_cap = (source_period_ema_ms >= 20.5) ? 16.0 : 12.2;
        const double avail = std::min(source_period_ema_ms * 0.78 - std::max(0.5, comp_ema_ms), max_cap);
        if (avail < 2.0 || (exp_work + 2.0) > avail) {
            return 0.0;
        }
        if (fit_streak < 3 && (npu_work_ema_ms + 3.2) > avail) {
            return 0.0;
        }
        return std::clamp(exp_work + 2.2, 2.0, avail);
    }

    void observe_wait_result(bool hit) {
        if (hit) {
            consecutive_misses = 0;
        } else {
            fit_streak = 0;
            consecutive_misses = 0;
            cooldown_frames = 90;
        }
    }

    double source_period_ms() const { return source_period_ema_ms; }
};

// -----------------------------------------------------------------------------
// NEON Confidence-Gated Pass-1 Delta Warp (Motion-Anchored Pass-1 Slipstream)
// -----------------------------------------------------------------------------
// Warps `anchor_delta` (aligned to `anchor_proxy`) by global shift (gx, gy) onto
// `cur_proxy`, attenuating disoccluded pixels smoothly to 0 via RGB L1 confidence.
// Returns mean confidence in [0, 1] across the grid.
inline float warp_pass1_delta_confidence_neon(
    const float* anchor_proxy, const float* anchor_delta, const float* cur_proxy,
    float* out_delta, int gw, int gh, int gx, int gy) {
    if (!anchor_proxy || !anchor_delta || !cur_proxy || !out_delta || gw <= 0 || gh <= 0) return 0.0f;
    const size_t total = size_t(gw) * size_t(gh);
    double sum_alpha = 0.0;
    const float32x4_t v_zero = vdupq_n_f32(0.0f);
    const float32x4_t v_one = vdupq_n_f32(1.0f);
    const float32x4_t v_thr = vdupq_n_f32(0.24f);
    const float32x4_t v_gain = vdupq_n_f32(8.0f);

    for (int y = 0; y < gh; ++y) {
        const int sy = y - gy;
        float* dst_row = out_delta + size_t(y) * size_t(gw) * 3;
        if (sy < 0 || sy >= gh) {
            std::memset(dst_row, 0, size_t(gw) * 3 * sizeof(float));
            continue;
        }
        const float* ap_row = anchor_proxy + size_t(sy) * size_t(gw) * 3;
        const float* ad_row = anchor_delta + size_t(sy) * size_t(gw) * 3;
        const float* cp_row = cur_proxy + size_t(y) * size_t(gw) * 3;

        const int x_begin = std::max(0, gx);
        const int x_end = std::min(gw, gw + gx);
        if (x_begin > 0) {
            std::memset(dst_row, 0, size_t(x_begin) * 3 * sizeof(float));
        }
        if (x_end < gw) {
            std::memset(dst_row + size_t(x_end) * 3, 0, size_t(gw - x_end) * 3 * sizeof(float));
        }

        int x = x_begin;
        float32x4_t v_row_alpha = v_zero;
        for (; x + 4 <= x_end; x += 4) {
            const int sx = x - gx;
            const float32x4x3_t ap = vld3q_f32(ap_row + size_t(sx) * 3);
            const float32x4x3_t cp = vld3q_f32(cp_row + size_t(x) * 3);
            const float32x4_t l1 = vaddq_f32(
                vaddq_f32(vabdq_f32(ap.val[0], cp.val[0]), vabdq_f32(ap.val[1], cp.val[1])),
                vabdq_f32(ap.val[2], cp.val[2]));
            const float32x4_t alpha = vmaxq_f32(v_zero, vminq_f32(v_one, vmulq_f32(vsubq_f32(v_thr, l1), v_gain)));
            v_row_alpha = vaddq_f32(v_row_alpha, alpha);
            float32x4x3_t ad = vld3q_f32(ad_row + size_t(sx) * 3);
            ad.val[0] = vmulq_f32(ad.val[0], alpha);
            ad.val[1] = vmulq_f32(ad.val[1], alpha);
            ad.val[2] = vmulq_f32(ad.val[2], alpha);
            vst3q_f32(dst_row + size_t(x) * 3, ad);
        }
        sum_alpha += double(vaddvq_f32(v_row_alpha));
        for (; x < x_end; ++x) {
            const int sx = x - gx;
            const float* ap = ap_row + size_t(sx) * 3;
            const float* cp = cp_row + size_t(x) * 3;
            const float* ad = ad_row + size_t(sx) * 3;
            const float l1 = std::fabs(ap[0] - cp[0]) + std::fabs(ap[1] - cp[1]) + std::fabs(ap[2] - cp[2]);
            const float alpha = std::clamp((0.24f - l1) * 8.0f, 0.0f, 1.0f);
            sum_alpha += double(alpha);
            dst_row[size_t(x) * 3 + 0] = ad[0] * alpha;
            dst_row[size_t(x) * 3 + 1] = ad[1] * alpha;
            dst_row[size_t(x) * 3 + 2] = ad[2] * alpha;
        }
    }
    return float(sum_alpha / double(total));
}

// -----------------------------------------------------------------------------
// Wilsjo2 OptiScaler-Inspired White Point / Paper White & Damped Exposure Anchor
// -----------------------------------------------------------------------------
enum class WhitePointMode : int {
    Off = 0,
    Auto = 1,
    Manual = 2,
};

struct WhitePointConfig {
    int mode = 0;         // 0=Off (1.00x SDR standard), 1=Auto Damped Anchor, 2=Manual
    int manual_pct = 100; // 70..150% (100% = 1.00x)
    bool operator==(WhitePointConfig o) const { return mode == o.mode && manual_pct == o.manual_pct; }
};

struct WhitePointAnchorTracker {
    float smoothed_wp = 1.0f;
    float prev_p50 = -1.0f;
    double last_eval_ms = -1.0;
    bool primed = false;

    void reset() {
        smoothed_wp = 1.0f;
        prev_p50 = -1.0f;
        last_eval_ms = -1.0;
        primed = false;
    }

    float evaluate(const float* proxy_rgb, int gw, int gh,
                   int off_x, int off_y, int fit_w, int fit_h,
                   WhitePointConfig cfg, double now_ms_val) {
        if (cfg.mode == int(WhitePointMode::Off)) {
            reset();
            return 1.0f;
        }
        if (cfg.mode == int(WhitePointMode::Manual)) {
            smoothed_wp = std::clamp(float(cfg.manual_pct) * 0.01f, 0.70f, 1.50f);
            primed = false;
            return smoothed_wp;
        }
        if (!proxy_rgb || gw <= 0 || gh <= 0 || fit_w <= 0 || fit_h <= 0) {
            return smoothed_wp;
        }
        // Sample interior active rectangle (ignoring outer 8% HUD/letterbox margins) at 2x2 stride.
        const int mx = std::max(0, fit_w / 12);
        const int my = std::max(0, fit_h / 12);
        const int x0 = std::clamp(off_x + mx, 0, gw - 1);
        const int x1 = std::clamp(off_x + fit_w - mx, x0 + 1, gw);
        const int y0 = std::clamp(off_y + my, 0, gh - 1);
        const int y1 = std::clamp(off_y + fit_h - my, y0 + 1, gh);

        uint32_t hist[64]{};
        uint32_t total = 0;
        uint32_t bright_cnt = 0;
        for (int y = y0; y < y1; y += 2) {
            const float* row = proxy_rgb + size_t(y) * size_t(gw) * 3;
            for (int x = x0; x < x1; x += 2) {
                const float* p = row + size_t(x) * 3;
                const float peak = std::max({p[0], p[1], p[2]});
                const int bin = std::clamp(int(peak * 63.0f + 0.5f), 0, 63);
                ++hist[bin];
                if (peak >= 0.88f) ++bright_cnt;
                ++total;
            }
        }
        if (total == 0) return smoothed_wp;

        auto pct_bin = [&](double q) -> float {
            const uint32_t target = std::max<uint32_t>(1u, uint32_t(std::ceil(q * double(total))));
            uint32_t acc = 0;
            for (int b = 0; b < 64; ++b) {
                acc += hist[b];
                if (acc >= target) return float(b) / 63.0f;
            }
            return 1.0f;
        };
        const float p50 = pct_bin(0.50);
        const float p985 = pct_bin(0.985);
        const float bright_frac = float(bright_cnt) / float(total);

        float w_target = 1.0f;
        if (p985 > 0.86f || bright_frac > 0.04f) {
            w_target = std::clamp(1.0f + 0.75f * std::max(0.0f, p985 - 0.86f) +
                                  0.55f * std::max(0.0f, bright_frac - 0.04f), 1.00f, 1.32f);
        } else if (p985 < 0.74f && p50 < 0.28f) {
            const float dark_blend = std::clamp((0.74f - p985) * 10.0f, 0.0f, 1.0f) *
                                     std::clamp((0.28f - p50) * 12.5f, 0.0f, 1.0f);
            const float dark_wp = std::clamp(p985 / 0.76f, 0.78f, 1.00f);
            w_target = 1.0f + dark_blend * (dark_wp - 1.0f);
        }

        const bool scene_cut = !primed || (prev_p50 >= 0.0f && std::fabs(p50 - prev_p50) > 0.22f);
        if (scene_cut) {
            smoothed_wp = w_target;
            primed = true;
        } else if (std::fabs(w_target - smoothed_wp) >= 0.022f) {
            const double dt = (last_eval_ms > 0.0) ? std::clamp(now_ms_val - last_eval_ms, 1.0, 250.0) : 16.67;
            const float alpha = 1.0f - std::exp(-float(dt) / 1200.0f);
            smoothed_wp += alpha * (w_target - smoothed_wp);
        }
        prev_p50 = p50;
        last_eval_ms = now_ms_val;
        smoothed_wp = std::clamp(smoothed_wp, 0.75f, 1.35f);
        return smoothed_wp;
    }
};

}  // namespace overlay_extras
