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
            if (session_) add(L"\\Energy Meter(SYSTEM)\\Power", c_system_);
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
        if (session_) last_system_w_ = watts(c_system_);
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
    void reset_query() {
        if (query_) PdhCloseQuery(query_);
        query_ = nullptr;
        c_npu_ = c_soc_ = c_system_ = nullptr;
        primed_ = false;
    }
    DWORD status_ = ERROR_SUCCESS;
    double retry_after_ms_ = 0;
    bool primed_ = false;
    double last_sample_ms_ = 0.0;
    double last_npu_w_ = -1.0;
    double last_soc_w_ = -1.0;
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
    bool local_motion = false;
    bool auto_preset = false;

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
        e.local_motion = j.value("local_motion", false);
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

}  // namespace overlay_extras
