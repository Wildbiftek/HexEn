#pragma once
#include "frame_pipeline.hpp"

// Sleek Interactive Real-Time 1x & 2x Ladder + Model Family Switcher Control Panel for Universal Hexagon Overlay.
// Features:
//   - Toggle Show/Hide anytime via Insert or Ctrl+Alt+M (WDA_EXCLUDEFROMCAPTURE so DLSS 5 never captures it!)
//   - Draggable dark-translucent topmost bar (WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED)
//   - Header model picker (Preset B <-> Preset A <-> User Bundles <-> Student V8, or Ctrl+Alt+F5)
//   - Live clickable 1x Ladder (320 / 384 / 448 / 512 / 640) & 2x Ladder (320 / 320>384 / 384 / 384>512 / 512 / 384>640 / 512>640)
//   - Live Split-Screen A/B Wipe (OFF / 50% / 25% / 75%, or Ctrl+Alt+C) + ON/Bypass, SYNC/ASYNC, Fast/JBU, Strength & Boost controls
//   - Zero external UI dependencies (pure double-buffered Win32 GDI)

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>
#include <vector>
#include "overlay_idle.hpp"
#include "foveated_nr.hpp"
#include "look_presets.hpp"
#include "overlay_post_view.hpp"
#include "overlay_tray.hpp"
#include "panel_strips.hpp"

namespace unified_panel {

struct LadderPreset {
    std::string id;
    std::string label;
    std::string short_label;
    std::string res_label;
    bool is_2x = false;
    int pass1_idx = 0;
    int pass2_idx = -1;
    double gop = 0.0;
    // Optional Global-Anchored Overlapped-Tile 4K Reference descriptor
    bool is_tile_ref = false;
    int ref_w = 0;
    int ref_h = 0;
    int global_idx = -1;
    int tile_idx = -1;
    float tile_overlap = 0.25f;
    int hf_radius = 48;
    foveated::Grid grid{};
    bool ui_hidden = false;
};

struct ModelFamilyTab {
    std::string id;
    std::string short_label;
};

struct PanelTelemetry {
    int foveated_preset = -1;
    std::string pair_grids,pair_center;
    overlay_extras::DeadlineState deadline_state = overlay_extras::DeadlineState::Burst;
    double fps = 0.0, fresh_hz=0.0, suppressed_pct=0.0;
    double npu_ms = 0.0;
    double total_ms = 0.0;
    int width = 0;
    int height = 0;
    bool is_dxgi = false;
    bool zero_copy_ion = false;
    bool family_switching = false;
    bool capture_denied = false;
    std::string capture_status, capture_detail, capture_target, capture_error;
    int capture_mode = 0, wgc_policy = 1;
    unsigned shortcut_failures = 0;
    std::string model_title;
    std::string header_title;
    double npu_hz = 0.0;
    double active_tops = 0.0;
    double sustained_tops = 0.0;
    int hwinfo_sources = 0;
    std::string protected_center;
    double npu_watts = -1.0;
    double soc_watts = -1.0;
    int ac = -1, battery = -1;
    std::string current_app_exe;
    bool current_app_pinned = false;
    std::string arch_badge;
    int thermal_state = 0; // 0=Cool, 1=Warm, 2=Hot
    bool thermal_sync_mode = false;
    bool thermal_stride_active = false;
    bool effective_share_cpu = false;
    int effective_white_point_pct = 100;
    int effective_white_point_milli = 1000;
    bool hdr_active = false;
    bool os_hdr_enabled = false;
    int sdr_white_nits = 240;
    std::string toast_text;
    std::string calibrated_objective;
    std::string calibrated_fallback_reason;
    std::string pipeline_renderer;
    bool framewarp_filling = false;
};

// The ticker is persistent. Opening the panel chooses preview or full screen.
constexpr int startup_folds(int saved,bool full=false) { return (saved&2) | int(full); }

// Prefer the selected pair, then a pair ending on the selected graph.
// At a missing rung (e.g. 448) prefer the nearest smaller result on a tie.
inline int lens_preset(const std::vector<LadderPreset>& presets,int selected) {
    const auto& requested=presets[selected];
    if(requested.is_2x && requested.pass2_idx>=0 && !requested.is_tile_ref) return selected;
    int best=selected,score=INT_MAX;
    for(int i=0;i<int(presets.size());++i) {
        const auto& p=presets[i];
        if(!p.is_2x || p.pass2_idx<0 || p.is_tile_ref) continue;
        int width=p.grid.w;
        for(const auto& graph:presets) if(graph.pass1_idx==p.pass2_idx) { width=graph.grid.w; break; }
        const int delta=width-requested.grid.w;
        const int cost=4*std::abs(delta)+2*(delta>0)+(p.pass1_idx!=p.pass2_idx);
        if(cost<score) { best=i; score=cost; }
    }
    return best;
}

struct PanelHooks {
    bool standalone=false;
    LensFeed* lens_feed=nullptr;
    ScreenSpecularEnv* screen_env=nullptr;
    int folded_strips=startup_folds(0);
    std::function<void(int)> save_folds;
    std::function<bool()> get_enabled;
    std::function<void(bool)> set_enabled;
    std::function<bool()> get_sync;
    std::function<void(bool)> set_sync;
    std::function<int()> get_deadline;
    std::function<void(int)> set_deadline;
    std::function<bool()> get_native;
    std::function<void(bool)> set_native;
    std::function<int()> get_strength;
    std::function<void(int)> set_strength;
    std::function<float()> get_boost;
    std::function<void()> cycle_boost;
    std::function<int()> get_split;
    std::function<void()> cycle_split;
    std::function<void(int)> set_split;
    std::function<int()> get_family;
    std::function<void(int)> set_family;
    std::function<int()> get_preset;
    std::function<void(int)> set_preset;
    std::function<void(int, int)> on_move;
    std::function<void()> on_hide;
    std::function<PanelTelemetry()> get_telemetry;
    std::function<bool()> get_mini;
    std::function<void(bool)> set_mini;
    std::function<void(bool)> set_compact;
    std::function<void(HexEnTray::Action)> capture;
    std::function<void(int)> set_wgc_policy;
    std::function<bool()> get_stall;
    std::function<hexen::Output()> output;
    std::function<std::string()> active_output;
    std::function<bool()> gpu_active;
    std::function<void()> toggle_output, switch_player;
    std::function<void(hexen::Output)> set_renderer;
    std::function<std::string()> renderer_reason;
    std::function<bool()> needs_window_lock;
    std::function<void()> lock_game_window;
    std::function<void(hexen::Rate)> set_rate;
    std::function<int()> camera_fov;
    std::function<void()> cycle_camera;
    std::function<bool()> can_framewarp, framewarp;
    std::function<void()> toggle_framewarp;
    std::function<std::string()> framewarp_status;
    std::function<bool()> can_auto_output,can_frame_gen,can_hdr,can_vulkan;
    std::function<bool()> can_refine, refine_tiles;
    std::function<void()> toggle_tiles;
    std::function<hexen::Rate()> effect_rate;
    std::function<void()> cycle_rate;
    std::function<bool()> sync_frame_gen;
    std::function<void()> toggle_frame_gen;
    std::function<bool()> predict_effect;
    std::function<void()> toggle_prediction;
    std::function<void(bool)> set_stall;
    std::function<overlay_extras::ImageTuning()> get_image;
    std::function<void(overlay_extras::ImageTuning)> set_image;
    std::function<foveated::Settings()> get_foveation;
    std::function<void(foveated::Settings)> set_foveation;
    std::function<bool()> allow_async_1x;
    std::function<void(int)> preview_strength;
    std::function<void()> save_settings;
    std::function<bool()> get_auto_preset;
    std::function<bool()> calibrated;
    std::function<void(bool)> set_auto_preset;
    std::function<int()> get_cooperation;
    std::function<bool()> cooperation_active;
    std::function<void()> cycle_cooperation;
    std::function<bool()> get_share_cpu;
    std::function<void(bool)> set_share_cpu;
    std::function<bool()> get_local_motion;
    bool history_lab=false;
    std::function<std::pair<int,int>()> get_history;
    std::function<void(int,int)> set_history;
    std::function<std::vector<float>()> history_map;
    std::function<void(bool)> set_local_motion;
    std::function<bool()> get_direct_drive;
    std::function<void(bool)> set_direct_drive;
    std::function<bool()> get_hud_guard;
    std::function<void(bool)> set_hud_guard;
    std::function<int()> get_surface_lock;
    std::function<void()> cycle_surface_lock;
    std::function<std::pair<int,int>()> get_white_point;
    std::function<void()> cycle_white_point;
    std::function<void(int)> set_white_point_pct;
    std::function<int()> get_hdr_mode;
    std::function<void()> cycle_hdr_mode;
    std::function<int()> get_nr_tone;
    std::function<void(int)> set_nr_tone;
    std::function<int()> get_nr_structure;
    std::function<void(int)> set_nr_structure;
    std::function<int()> get_look_preset;
    std::function<void()> cycle_look_preset;
    std::function<void(int)> set_look_preset;
    std::function<void()> reset_image_extras;
    std::function<int()> get_xray;
    std::function<void()> cycle_xray;
    std::function<void(int)> set_xray;
    std::function<void()> trigger_snapshot;
    std::function<void()> toggle_pin_app;
    std::function<void()> on_visible_tick;
};

class OverlayControlPanel {
public:
    OverlayControlPanel() = default;
    ~OverlayControlPanel() { destroy(); }

    void create(HINSTANCE inst, const std::vector<LadderPreset>& presets,
                const std::vector<ModelFamilyTab>& families, PanelHooks hooks,
                bool show_initially, int init_x = 24, int init_y = 24,
                HWND owner_hwnd = nullptr, bool stop_timer_when_hidden = true,
                bool start_mini = false, bool start_compact = false) {
        classic_=false;
        selected_=Step::Rate;
        tab_=0;
        presets_ = presets;
        page_=BtnKind::Presets;
        families_ = families;
        hooks_ = std::move(hooks);
        folded_=hooks_.folded_strips&3;
        stop_timer_when_hidden_ = stop_timer_when_hidden;
        mini_mode_ = start_mini;
        compact_ = start_compact;
        layout_buttons();

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &OverlayControlPanel::wnd_proc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"DLSS5HexagonUnifiedControlPanel";
        RegisterClassExW(&wc);

        const DWORD ex = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_NOACTIVATE;
        hwnd_ = CreateWindowExW(
            ex, wc.lpszClassName, L"HexEn Control Panel",
            WS_POPUP, init_x, init_y, panel_w_, panel_h_,
            owner_hwnd, nullptr, inst, this);
        if (!hwnd_) return;

        SetLayeredWindowAttributes(hwnd_, 0, 255, LWA_ALPHA);
        // Critical: exclude control panel from WGC/DXGI capture so DLSS 5 never processes it!
        SetWindowDisplayAffinity(hwnd_, WDA_EXCLUDEFROMCAPTURE);

        font_title_ = CreateFontW(-14, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        font_body_  = CreateFontW(-12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        font_bold_  = CreateFontW(-12, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        font_display_ = CreateFontW(-13,0,0,0,FW_BOLD,FALSE,FALSE,FALSE,DEFAULT_CHARSET,
                                   OUT_DEFAULT_PRECIS,CLIP_DEFAULT_PRECIS,CLEARTYPE_QUALITY,
                                   FIXED_PITCH|FF_MODERN,L"Consolas");
        font_small_ = CreateFontW(-11, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

        lens_.create(hwnd_,true,hooks_.lens_feed,font_bold_,hooks_.screen_env);
        marquee_.create(hwnd_,false,nullptr,font_display_);
        emblem_.create(hwnd_,hooks_.screen_env);
        lens_.on_loupe_deployed = [this](bool deployed) { emblem_.set_loupe_deployed(deployed); };
        set_effect_active(hooks_.get_enabled && hooks_.get_enabled());
        if (!stop_timer_when_hidden_ || show_initially) {
            SetTimer(hwnd_, kRefreshTimerId, 250, nullptr);
            timer_active_ = true;
        } else {
            timer_active_ = false;
        }
        reflow();
        if (show_initially) {
            show(true);
        }
    }

    void destroy() {
        dashboard_surface_.release();
        emblem_.destroy();
        lens_.destroy();
        marquee_.destroy();
        if (hwnd_) {
            if (timer_active_) {
                KillTimer(hwnd_, kRefreshTimerId);
                timer_active_ = false;
            }
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
            clip_w_=clip_h_=0;
            parked_=false;
        }
        if(font_display_) { DeleteObject(font_display_); font_display_=nullptr; }
        if (font_title_) { DeleteObject(font_title_); font_title_ = nullptr; }
        if (font_body_)  { DeleteObject(font_body_);  font_body_ = nullptr; }
        if (font_bold_)  { DeleteObject(font_bold_);  font_bold_ = nullptr; }
        if (font_small_) { DeleteObject(font_small_); font_small_ = nullptr; }
    }

    void show(bool vis) {
        if (!hwnd_) return;
        if (vis && !visible_) {
            folded_=hooks_.standalone?3:startup_folds(folded_,hooks_.get_enabled && hooks_.get_enabled());
            lens_.scale=PanelStrip::kDefaultScale;
            lens_.set_docked(true);
            reflow();
        }
        if (!vis) finish_drag();
        visible_ = vis;
        bind_grab(vis);
        if(!vis) sync_strips();
        if (vis) {
            if (stop_timer_when_hidden_ && !timer_active_) {
                SetTimer(hwnd_, kRefreshTimerId, 250, nullptr);
                timer_active_ = true;
            }
            visible_tick_div_ = 1;
            sync_strips();
            if (shows_power() && hooks_.on_visible_tick) hooks_.on_visible_tick();
            last_paint_sig_.clear();
            SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            SetWindowDisplayAffinity(hwnd_, WDA_EXCLUDEFROMCAPTURE);
            InvalidateRect(hwnd_, nullptr, FALSE);
        } else {
            if (stop_timer_when_hidden_ && timer_active_) {
                KillTimer(hwnd_, kRefreshTimerId);
                timer_active_ = false;
            }
            ShowWindow(hwnd_, SW_HIDE);
        }
    }

    void fold_for_effect() {
        set_effect_active(true);
        if(folded_&1) return;
        folded_|=1;
        if(visible_) reflow();
    }
    void set_effect_active(bool on) {
        emblem_.set_effect_active(on);
        lens_.set_effect_active(on);
    }
    void toggle() { show(!visible_); }
    bool is_visible() const { return visible_; }
    bool is_mini_mode() const { return mini_mode_; }
    bool is_compact() const { return compact_; }
    void toggle_compact() {
        compact_ = !compact_;
        reflow();
        if (hooks_.set_compact) hooks_.set_compact(compact_);
    }
    void cancel_drag() {
        if (drag_ < 0) return;
        drag_ = -1;
        if (GetCapture() == hwnd_) ReleaseCapture();
    }
    bool find_button(const std::string& text, RECT& rect) const {
        for (const auto& b : buttons_) if (b.text == text && (b.kind!=BtnKind::Raise || parked_)) { rect=b.rc; return true; }
        return false;
    }
    int panel_width() const { return panel_w_; }
    int panel_height() const { return panel_h_; }
    void set_mini_mode(bool m) {
        if (mini_mode_ == m) return;
        mini_mode_ = m;
        reflow();
    }
    bool is_timer_active() const { return timer_active_; }
    uint64_t refresh_timer_ticks() const { return refresh_timer_ticks_.load(std::memory_order_relaxed); }
    void reset_refresh_timer_ticks() { refresh_timer_ticks_.store(0, std::memory_order_relaxed); }
    HWND hwnd() const { return hwnd_; }
    void repaint() { if (hwnd_ && visible_) InvalidateRect(hwnd_, nullptr, FALSE); }

    bool find_sync_checkbox_rect(RECT& out) const {
        for (const auto& b : buttons_) {
            if (b.kind == BtnKind::ToggleSync) {
                out = b.rc;
                return true;
            }
        }
        return false;
    }

    bool find_motion_rect(RECT& out, bool tools) const {
        for (const auto& b : buttons_) {
            if (b.kind == (tools ? BtnKind::Tools : BtnKind::ToggleLocalMotion)) {
                out = b.rc;
                return true;
            }
        }
        return false;
    }

    bool find_deadline_rect(RECT& out, bool rate) const {
        for (const auto& b : buttons_) {
            if (b.kind == (rate ? BtnKind::DeadlineRate : BtnKind::ToggleDeadline)) {
                out = b.rc;
                return true;
            }
        }
        return false;
    }

    std::string debug_paint_signature() const { return build_paint_signature(); }

    void update_presets(const std::vector<LadderPreset>& presets) {
        presets_ = presets;
        reflow();
    }

private:
#ifdef HEXEN_PANEL_TESTS
    friend struct PanelProbe;
#endif
    bool capture_sync_layout_ = false, capture_tiles_layout_ = false;
    bool tiles_available() const {
        if(!hooks_.can_refine || !hooks_.can_refine() || !hooks_.refine_tiles || !hooks_.toggle_tiles) return false;
        if(hooks_.get_sync && hooks_.get_sync())
            return hooks_.sync_frame_gen && hooks_.sync_frame_gen() &&
                   (!hooks_.can_frame_gen || hooks_.can_frame_gen());
        return hooks_.effect_rate && (hooks_.effect_rate()==hexen::Rate::AdaptiveHalf ||
            (hooks_.effect_rate()!=hexen::Rate::Full && hooks_.predict_effect && hooks_.predict_effect()));
    }
    bool compact_ = false;
    foveated::Settings pending_focus_{};
    int capture_width_=0,capture_height_=0;
    int drag_ = -1;
    overlay_extras::ImageTuning stored_image_{};
    int stored_tone_ = 100;
    int stored_structure_ = 100;
    bool have_stored_image_ = false;
    PanelStrip lens_,marquee_;
    PanelEmblem emblem_;
    bool animate_next_lens_=false;
    int folded_=0;
    void place_emblem(RECT r) {
        if (!emblem_.window) return;
        const bool show_em = visible_;
        emblem_.show(show_em);
        if (!show_em) return;
        // Crisp artwork box seated flush in the top-left corner while dramatically breaking out the top!
        // PanelEmblem automatically adds a transparent unclipped glow halo around all 4 sides.
        int ew = 72, eh = 56, ox = -8, oy = -20;
        if (dashboard() && logical_w_ > 0 && logical_h_ > 0) {
            if (mini_mode_) {
                ew = std::max(28, MulDiv(54, panel_w_, logical_w_));
                eh = std::max(22, MulDiv(42, panel_h_, logical_h_));
                ox = -MulDiv(8, panel_w_, logical_w_);
                oy = -MulDiv(10, panel_h_, logical_h_);
            } else if (hooks_.standalone) {
                ew = std::max(38, MulDiv(74, panel_w_, logical_w_));
                eh = std::max(30, MulDiv(58, panel_h_, logical_h_));
                ox = -MulDiv(8, panel_w_, logical_w_);
                oy = -MulDiv(20, panel_h_, logical_h_);
            } else if (compact_) {
                ew = std::max(30, MulDiv(56, panel_w_, logical_w_));
                eh = std::max(24, MulDiv(44, panel_h_, logical_h_));
                ox = -MulDiv(12, panel_w_, logical_w_);
                oy = -MulDiv(16, panel_h_, logical_h_);
            } else {
                ew = std::max(56, MulDiv(116, panel_w_, logical_w_));
                eh = std::max(44, MulDiv(90, panel_h_, logical_h_));
                ox = -MulDiv(10, panel_w_, logical_w_);
                oy = -MulDiv(34, panel_h_, logical_h_);
            }
        }
        emblem_.place(r, ew, eh, ox, oy);
        lens_.set_logo_anchor(emblem_.window, emblem_.art_screen_rect());
    }
    void toggle_strip(int bit,bool cycle=false) {
        if(bit!=1 && bit!=2) return;
        if(bit==1 && (folded_&1) && hooks_.get_enabled && hooks_.get_enabled()) {
            if(!hooks_.set_enabled) return;
            hooks_.set_enabled(false);
        }
        if(bit==1 && cycle && !(folded_&1) && lens_.scale < PanelStrip::kZoomScale - 0.1f) {
            lens_.scale=PanelStrip::kZoomScale;
            animate_next_lens_=true;
            reflow();
            return;
        }
        folded_^=bit;
        if(bit==1) {
            lens_.scale=PanelStrip::kDefaultScale;
            if(folded_&1) lens_.set_docked(true);
        }
        reflow();
        if(hooks_.save_folds) hooks_.save_folds(folded_);
    }
    bool shows_power() const {
        return dashboard() || mini_mode_ || marquee_.shown() || (!compact_ && page_==BtnKind::Tools);
    }
    void update_strips() {
        const bool on=hooks_.get_enabled && hooks_.get_enabled();
        set_effect_active(on);
        if (!marquee_.shown() && !lens_.shown()) return;
        auto tel=hooks_.get_telemetry ? hooks_.get_telemetry() : PanelTelemetry{};
        lens_.update(tel,on);
        marquee_.update(tel,on,!on && lens_.shown());
    }
    static constexpr int grip_top=35, grip_h=26, parked_h=grip_top+grip_h+4;
    int clip_h_=0, clip_w_=0;
    bool parked_=false;
    int reserved_tail() const {
        if(mini_mode_ || (folded_&2)) return 0;
        return dashboard() && logical_w_>0
            ? std::max(1,MulDiv(PanelStrip::tape_h,panel_w_,logical_w_))
            : PanelStrip::tape_h;
    }
    int lens_room(RECT area) const {
        return std::max(0,int(area.bottom-area.top)-panel_h_-reserved_tail());
    }
    // A topmost layered window would otherwise cover the taskbar or a lower
    // monitor. Limit painting AND hit testing, without resizing the layout.
    void update_edge(RECT r, RECT area) {
        const int remaining=area.bottom-r.top;
        const int clip=remaining<panel_h_ ? std::max(1,remaining) : 0;
        const bool parked=!mini_mode_ && remaining<panel_h_+reserved_tail();
        if(parked_!=parked) {
            parked_=parked;
            hover_idx_=-1;
            InvalidateRect(hwnd_,nullptr,FALSE);
        }
        if(clip!=clip_h_ || (clip && clip_w_!=panel_w_)) {
            HRGN region=clip ? CreateRectRgn(0,0,panel_w_,clip) : nullptr;
            if(!clip || region) {
                if(SetWindowRgn(hwnd_,region,TRUE)) {
                    clip_h_=clip;
                    clip_w_=panel_w_;
                } else if(region) DeleteObject(region);
            }
        }
        marquee_.show(visible_ && !mini_mode_ && !(folded_&2) && !parked_);
    }
    void sync_strips() {
        RECT r{};
        if(!GetWindowRect(hwnd_,&r)) return;
        const RECT area=PanelStrip::panel_area(r);
        update_edge(r,area);
        const bool use=visible_ && !mini_mode_;
        lens_.headroom=lens_room(area);
        const bool room=!lens_.docked || LensShape::fit(panel_w_,lens_.scale,
            area.right-area.left,lens_.headroom).cy>0;
        marquee_.strip_h=dashboard() && logical_w_>0
            ? std::max(1,MulDiv(PanelStrip::tape_h,panel_w_,logical_w_))
            : PanelStrip::tape_h;
        // Always anchor the top-left emblem BEFORE showing/folding THE Loupe so its
        // behind <-> in-front transition tracks the exact logo rect and Z-order!
        set_effect_active(hooks_.get_enabled && hooks_.get_enabled());
        place_emblem(r);
        if(use) {
            lens_.show(!(folded_&1) && room);
            const bool anim = animate_next_lens_;
            animate_next_lens_ = false;
            lens_.place(anim);
            marquee_.place();
            update_strips();
        } else {
            lens_.hide_immediate();
            emblem_.set_loupe_deployed(false);
            animate_next_lens_ = false;
        }
    }
    void fit_in(RECT& r,RECT area,bool restore=false) const {
        const SIZE glass=mini_mode_ || (folded_&1) || !lens_.docked ? SIZE{} :
            LensShape::fit(panel_w_,lens_.scale,area.right-area.left,lens_room(area));
        const int overhang=glass.cx ? LensShape::anchor(glass.cx)-panel_w_/2 : 0;
        const int right=glass.cx ? glass.cx-panel_w_-overhang : 0;
        const int keep=mini_mode_ ? panel_h_ : restore ? panel_h_+reserved_tail() :
            dashboard()?MulDiv(panel_h_,60,logical_h_):parked_h;
        r.left=std::max(area.left+std::max(0,overhang),std::min(r.left,area.right-panel_w_-std::max(0,right)));
        r.top=std::max(area.top+glass.cy,std::min(r.top,area.bottom-keep));
        r.right=r.left+panel_w_;
        r.bottom=r.top+panel_h_;
    }
    void fit_panel(RECT& r) const {
        fit_in(r,PanelStrip::panel_area(r));
    }
    void raise_panel() {
        RECT r{};
        if(!GetWindowRect(hwnd_,&r)) return;
        fit_in(r,PanelStrip::panel_area(r),true);
        SetWindowPos(hwnd_,nullptr,r.left,r.top,0,0,SWP_NOACTIVATE|SWP_NOZORDER|SWP_NOSIZE);
        sync_strips();
        if(hooks_.on_move) hooks_.on_move(int(r.left),int(r.top));
    }
    void reflow() {
        finish_drag();
        last_paint_sig_.clear();
        hover_idx_ = -1;
        layout_buttons();
        if (hwnd_) {
            RECT wr{};
            GetWindowRect(hwnd_, &wr);
            fit_panel(wr);
            SetWindowPos(hwnd_, HWND_TOPMOST, wr.left, wr.top, panel_w_, panel_h_,
                         SWP_NOACTIVATE | (visible_ ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
            sync_strips();
            if (visible_) {
                if (shows_power() && hooks_.on_visible_tick) {
                    hooks_.on_visible_tick();
                    visible_tick_div_=1;
                }
                SetWindowDisplayAffinity(hwnd_, WDA_EXCLUDEFROMCAPTURE);
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
        }
    }

    static constexpr UINT_PTR kRefreshTimerId = 201;

    enum class BtnKind {
        Close, InputHistory, Navigate, Dashboard,
        ToggleMini,
        Compact, FoldStrip, HideLens, DockLens, Raise, StepPreset, CurrentPreset, Presets, Image, Capture, CaptureAction, WindowInterval,
        Slider, ResetImage, StoreImage, RestoreImage,
        Fovea, Foveation, SingleMode, PairMode, PreviewInput, Outline, ResetFocus,
        Models, ModelPage,
        Tools,
        Family,
        Preset,
        ToggleEnabled,
        ToggleSync,
        ToggleDeadline,
        DeadlineRate,
        ToggleNative,
        CycleBoost,
        CycleSplit,
        ToggleAuto,
        ToggleHudGuard,
        CycleHdr,
        CycleWhitePoint,
        CycleSurfaceLock,
        ToggleLocalMotion, ToggleDirectDrive, ShareCpu, StallRefresh, Output, EffectRate, Prediction, RefineTiles, FrameGen,
        CycleXray,
        SnapPng,
        PinApp,
    };

    BtnKind page_=BtnKind::Presets;
    static constexpr int history_toggle=0, history_cycle=-1, history_reset=-2, history_map=-3;
    bool history_map_visible_=false;
    static constexpr int models_per_page=5;
    int model_page_=0;
    std::vector<std::pair<int,const wchar_t*>> headings_;
    int info_top_=0;
    static bool tab(BtnKind k) {
        return k==BtnKind::Presets || k==BtnKind::Image || k==BtnKind::Tools ||
               k==BtnKind::Capture || k==BtnKind::Fovea;
    }

    struct Button {
        RECT rc{};
        BtnKind kind = BtnKind::Preset;
        int param = 0;
        std::string text;
        std::string sub;
    };

    #include "pipeline_panel.hpp"

    void layout_buttons() {
        if (dashboard()) { layout_dashboard(); return; }
        info_top_=0;
        layout_controls();
        if(mini_mode_) return;
        if(hooks_.set_renderer) {
            buttons_.erase(std::remove_if(buttons_.begin(),buttons_.end(),
                [](const Button& b){return b.kind==BtnKind::Models;}),buttons_.end());
            buttons_.push_back({{63,5,160,29},BtnKind::Dashboard,0,"Pipeline",""});
        }
        for(auto& b:buttons_) if(b.rc.top>=grip_top) OffsetRect(&b.rc,0,grip_h);
        for(auto& h:headings_) h.first+=grip_h;
        if(!IsRectEmpty(&rc_deadline_status_)) OffsetRect(&rc_deadline_status_,0,grip_h);
        info_top_+=grip_h;
        y_footer_+=grip_h;
        panel_h_+=grip_h;
        buttons_.push_back({{10,grip_top+1,68,grip_top+grip_h-1},BtnKind::Raise,0,"Raise",""});
        if(!(folded_&1)) buttons_.push_back({{panel_w_-114,grip_top+1,panel_w_-71,grip_top+grip_h-1},BtnKind::HideLens,0,"Fold",""});
        if(!(folded_&1)) buttons_.push_back({{panel_w_-68,grip_top+1,panel_w_-10,grip_top+grip_h-1},BtnKind::DockLens,0,
                                             lens_.docked?"Float":"Dock",""});
    }
    void layout_controls() {
        buttons_.clear();
        headings_.clear();
        if (mini_mode_) {
            panel_w_ = 244;
            panel_h_ = 28;
            buttons_.push_back({{216, 3, 240, 25}, BtnKind::ToggleMini, 0, "+", ""});
            return;
        }

        panel_w_ = compact_ ? 284 : 396;
        rc_deadline_status_ = {};
        const int pad = 12;
        const int inner_w = panel_w_ - pad * 2;

        // The switches remain accessible when both sections are folded.
        buttons_.push_back({{panel_w_-227,6,panel_w_-173,28},BtnKind::FoldStrip,1,"Lens",""});
        buttons_.push_back({{panel_w_-170,6,panel_w_-126,28},BtnKind::FoldStrip,2,"Ticker",""});
        // Mini-collapse + Close buttons in header bar
        buttons_.push_back({{panel_w_ - 60, 6, panel_w_ - 36, 28}, BtnKind::ToggleMini, 0, "_", ""});
        buttons_.push_back({{panel_w_ - 32, 6, panel_w_ - 8, 28}, BtnKind::Close, 0, "X", ""});

        buttons_.push_back({{panel_w_-123,6,panel_w_-63,28},BtnKind::Compact,0,
                            compact_ ? "Expand" : "Compact",""});
        if (compact_) {
            buttons_.push_back({{10,40,106,66},BtnKind::ToggleEnabled,0,"Effect",""});
            buttons_.push_back({{112,40,189,66},BtnKind::ToggleSync,0,"Sync",""});
            buttons_.push_back({{195,40,274,66},BtnKind::Image,0,"Image",""});
            buttons_.push_back({{10,72,40,98},BtnKind::StepPreset,-1,"<",""});
            buttons_.push_back({{46,72,238,98},BtnKind::CurrentPreset,0,"Presets",""});
            buttons_.push_back({{244,72,274,98},BtnKind::StepPreset,1,">",""});
            buttons_.push_back({{10,103,274,131},BtnKind::Slider,0,"Strength",""});
            buttons_.push_back({{10,136,165,162},BtnKind::ToggleLocalMotion,0,"Local motion",""});
            buttons_.push_back({{171,136,274,162},BtnKind::CycleSplit,0,"Split",""});
            const bool quick=hooks_.get_history && !hooks_.history_lab;
            if(quick) buttons_.push_back({{10,167,165,193},BtnKind::InputHistory,history_toggle,"Neural history",""});
            buttons_.push_back({{quick?171:10,167,274,193},BtnKind::Capture,0,"Capture",""});
            y_footer_=196;
            panel_h_=246-grip_h;
            return;
        }
        if (families_.size()>1)
            buttons_.push_back({{64,6,166,28}, BtnKind::Models,0,"Models",""});

        // A stable control strip and tab bar keep all primary actions in place.
        int y=40;
        auto add=[&](BtnKind kind,const std::string& name,int x,int width,int param=0,int h=27) {
            buttons_.push_back({{pad+x,y,pad+x+width,y+h},kind,param,name,""});
        };
        auto cell=[&](BtnKind kind,const std::string& name,int col,int count,int param=0,int h=27) {
            int start=col*(inner_w+6)/count;
            add(kind,name,start,(col+1)*(inner_w+6)/count-start-6,param,h);
        };
        auto heading=[&](const wchar_t* label) {
            headings_.push_back({y,label});
            y+=21;
        };
        add(BtnKind::StepPreset,"<",0,32,-1);
        add(BtnKind::CurrentPreset,"Current",38,inner_w-76);
        add(BtnKind::StepPreset,">",inner_w-32,32,1);
        y=94;
        cell(BtnKind::ToggleEnabled,"Effect",0,4);
        cell(BtnKind::ToggleSync,"Sync",1,4);
        cell(BtnKind::ToggleAuto,"Auto preset",2,4);
        cell(BtnKind::CycleSplit,"Split",3,4);
        y=130;
        cell(BtnKind::Presets,"Presets",0,5);
        cell(BtnKind::Image,"Image",1,5);
        cell(BtnKind::Fovea,"Fovea",2,5);
        cell(BtnKind::Tools,"Tools",3,5);
        cell(BtnKind::Capture,"Capture",4,5);
        y=168;
        auto motion=[&]() {
            if (hooks_.get_local_motion && hooks_.set_local_motion) {
                if (page_==BtnKind::Tools && hooks_.get_share_cpu && hooks_.set_share_cpu) {
                    if (hooks_.get_direct_drive && hooks_.set_direct_drive) {
                        cell(BtnKind::ToggleLocalMotion,"Local motion",0,3);
                        cell(BtnKind::ToggleDirectDrive,"Direct Drive",1,3);
                        cell(BtnKind::ShareCpu,"Share CPU",2,3);
                    } else {
                        cell(BtnKind::ToggleLocalMotion,"Local motion",0,2);
                        cell(BtnKind::ShareCpu,"Share CPU",1,2);
                    }
                } else add(BtnKind::ToggleLocalMotion,"Local motion",0,inner_w);
                y+=32;
            }
        };
        switch (page_) {
        case BtnKind::Presets: {
            // Group by cost structure. Button parameters remain manifest indices,
            // so preset stepping and persisted choices keep their original order.
            const wchar_t* titles[]={L"Single pass",L"Two passes  /  same grid",
                                    L"Two passes  /  mixed grids",L"Tiled stills"};
            bool has_same_2x = false;
            for (const auto& p : presets_) {
                if (!p.ui_hidden && !p.is_tile_ref && p.is_2x && (p.pass2_idx < 0 || p.pass1_idx == p.pass2_idx)) {
                    has_same_2x = true;
                    break;
                }
            }
            for (int group=0;group<4;++group) {
                std::vector<int> ids;
                for(int i=0;i<int(presets_.size());++i) {
                    const auto& p=presets_[i];
                    if (p.ui_hidden) continue;
                    const int type=p.is_tile_ref ? 3 : !p.is_2x ? 0 :
                        (p.pass2_idx<0 || p.pass1_idx==p.pass2_idx) ? 1 : 2;
                    if(type==group) ids.push_back(i);
                }
                if (ids.empty()) continue;
                heading((group == 2 && !has_same_2x) ? L"Two passes" : titles[group]);
                const int cols=std::min(group==0?5:group==2?4:3,int(ids.size()));
                for(int k=0;k<int(ids.size());++k) {
                    const int n=std::min(cols,int(ids.size())-k/cols*cols);
                    const auto& p=presets_[ids[k]];
                    std::string label=p.short_label.empty()?p.id:p.short_label;
                    if (!p.is_tile_ref && label.rfind(p.is_2x?"2x ":"1x ",0)==0) label.erase(0,3);
                    if (auto arrow=label.find('>');arrow!=std::string::npos)
                        label.replace(arrow,1," \xe2\x86\x92 ");
                    cell(BtnKind::Preset,label,k%cols,n,ids[k],34);
                    if (k%cols==cols-1 || k+1==int(ids.size())) y+=39;
                }
                y+=11;
            }
            // Give the main control a fixed baseline across the common ladders.
            y=std::max(y,384);
            heading(L"Enhancement");
            add(BtnKind::Slider,"Strength",0,inner_w,0,32);
            y+=38;
            break;
        }
        case BtnKind::Models: {
            heading(L"Installed models");
            const int count=int(families_.size());
            const int last=std::max(0,count-1)/models_per_page;
            model_page_=std::clamp(model_page_,0,last);
            const int first=model_page_*models_per_page;
            for(int i=first;i<std::min(first+models_per_page,count);++i) {
                add(BtnKind::Family,families_[i].short_label,0,inner_w,i,35);
                y+=41;
            }
            if(last) {
                y=400;
                add(BtnKind::ModelPage,"Previous",0,115,-1);
                add(BtnKind::ModelPage,"Next",inner_w-115,115,1);
            }
            break;
        }
        case BtnKind::Image: {
            heading(L"Neural correction");
            const char* labels[]={"Strength","Lighting","Color","Detail","Highlight guard","Paper white"};
            const int params[]={0,1,2,3,4,9};
            for(int i=0;i<6;++i) {
                add(BtnKind::Slider,labels[i],0,inner_w,params[i],22);
                y+=24;
            }
            cell(BtnKind::Slider,"Tone",0,2,10,23);
            cell(BtnKind::Slider,"Structure",1,2,11,23);
            y+=25;
            y+=3;
            cell(BtnKind::CycleHdr,"HDR",0,3,0,25);
            cell(BtnKind::CycleWhitePoint,"White point",1,3,0,25);
            cell(BtnKind::CycleSurfaceLock,"Surface lock",2,3,0,25);
            y+=29;
            cell(BtnKind::CycleBoost,"Boost",0,3,0,25);
            cell(BtnKind::ToggleNative,"Filter",1,3,0,25);
            cell(BtnKind::ToggleHudGuard,"HUD",2,3,0,25);
            y+=29;
            cell(BtnKind::StoreImage,"Store A",0,3,0,25);
            cell(BtnKind::RestoreImage,"Swap A/B",1,3,0,25);
            cell(BtnKind::ResetImage,"Reset tuning",2,3,0,25);
            y+=28;
            break;
        }
        case BtnKind::Fovea: {
            add(BtnKind::Foveation,"Foveated NR",0,157);
            add(BtnKind::PairMode,"1x only",163,103);
            add(BtnKind::ResetFocus,"Reset center and views",272,100);
            y+=32;
            const char* singles[]={"1x Step","1x 384","1x 320","1x 640+"};
            for(int i=0;i<4;++i) add(BtnKind::SingleMode,singles[i],93+285*i/4,285*(i+1)/4-285*i/4-6,i,25);
            y+=29;
            const char* modes[]={"Step","Balanced","Dense","Step","Mixed","Fast"};
            for (int row=0;row<2;++row) {
                for(int col=0;col<3;++col) {
                    int i=row*3+col;
                    add(BtnKind::PairMode,modes[i],93+95*col,89,i+1,25);
                }
                y+=29;
            }
            motion();
            const char* labels[]={"Center width","Center height","X offset","Y offset"};
            for(int i=0;i<4;++i) {
                cell(BtnKind::Slider,labels[i],i%2,2,5+i,28);
                if(i%2) y+=32;
            }
            auto views=[&](BtnKind kind,std::initializer_list<const char*> labels) {
                int i=0,n=int(labels.size());
                for(auto label:labels) {
                    add(kind,label,93+285*i/n,285*(i+1)/n-285*i/n-6,i,25);
                    ++i;
                }
                y+=29;
            };
            views(BtnKind::PreviewInput,{"Output","Pass 1","Pass 2"});
            views(BtnKind::Outline,{"Off","P1","P2","Both"});
            ++y;
            break;
        }
        case BtnKind::Tools:
            heading(L"Motion and timing");
            motion();
            if (hooks_.get_deadline && hooks_.set_deadline) {
                add(BtnKind::ToggleDeadline,"NPU deadline",0,183);
                add(BtnKind::DeadlineRate,"Rate",189,76);
                rc_deadline_status_={pad+271,y,pad+inner_w,y+27};
                y+=34;
            }
            if(hooks_.get_history) {
                if(hooks_.history_lab) {
                    cell(BtnKind::InputHistory,"History mode",0,3,history_toggle);
                    cell(BtnKind::InputHistory,"History strength",1,3,history_cycle);
                    cell(BtnKind::InputHistory,"Reset history",2,3,history_reset);
                } else {
                    add(BtnKind::InputHistory,"Neural history",0,183,history_toggle);
                    for(int i=0;i<4;++i) {
                        const int mix=25*(i+1);
                        const int x=i*189/4;
                        add(BtnKind::InputHistory,std::to_string(mix)+"%",189+x,(i+1)*189/4-x-6,mix);
                    }
                }
                y+=34;
            } else {
                y+=7;
                heading(L"Inspection");
            }
            cell(BtnKind::CycleXray,"X-Ray",0,hooks_.history_map?3:2);
            cell(BtnKind::SnapPng,"Snap PNG",1,hooks_.history_map?3:2);
            if(hooks_.history_map) cell(BtnKind::InputHistory,"History map",2,3,history_map);
            y+=hooks_.get_history?36:42;
            heading(history_map_visible_ && hooks_.history_map ? L"Input history   /   final pass" : L"Live performance");
            info_top_=y;
            y+=101;
            break;
        case BtnKind::Capture: {
            heading(L"Capture source");
            auto action=[&](int col,int count,HexEnTray::Action a,const char* label) {
                cell(BtnKind::CaptureAction,label,col,count,int(a));
            };
            add(BtnKind::CaptureAction,"Auto",0,76,int(HexEnTray::AutoCapture));
            add(BtnKind::CaptureAction,"WGC",80,76,int(HexEnTray::WindowsCapture));
            add(BtnKind::CaptureAction,"DXGI",160,76,int(HexEnTray::Duplication));
            add(BtnKind::CaptureAction,"Retry capture",240,inner_w-240,int(HexEnTray::Retry));
            y+=33;
            action(0,2,HexEnTray::LockGame,"Lock in 3 seconds");
            action(1,2,HexEnTray::Monitor,"Whole display");
            y+=38;
            heading(L"Window timing");
            const char* intervals[]={"System","Async only","Always","Adaptive","Eco"};
            const int widths[]={70,88,68,78,52};
            int x=0;
            for(int i=0;i<5;++i) {
                add(BtnKind::WindowInterval,intervals[i],x,widths[i],i);
                x+=widths[i]+4;
            }
            y+=31;
            info_top_=y;
            y+=104;
            if (hooks_.output && hooks_.toggle_output && hooks_.get_stall && hooks_.set_stall) {
                cell(BtnKind::Output,"Output",0,2);
                cell(BtnKind::StallRefresh,"Stall-aware refresh",1,2);
                y+=30;
            } else if (hooks_.get_stall && hooks_.set_stall) {
                add(BtnKind::StallRefresh,"Stall-aware refresh",0,inner_w);
                y+=30;
            }
            break;
        }
        default: break;
        }
        y=std::max(451,y+3);
        if (page_==BtnKind::Capture) {
            capture_tiles_layout_=tiles_available();
            capture_sync_layout_=hooks_.get_sync && hooks_.get_sync();
            if(capture_sync_layout_ && hooks_.sync_frame_gen && hooks_.toggle_frame_gen) {
                cell(BtnKind::FrameGen,"Sync frame gen",0,capture_tiles_layout_?2:1);
                if(capture_tiles_layout_) cell(BtnKind::RefineTiles,"Tiles",1,2);
            } else if(hooks_.effect_rate && hooks_.cycle_rate && hooks_.predict_effect && hooks_.toggle_prediction) {
                const bool experiment=hooks_.effect_rate()!=hexen::Rate::Full;
                const int cells=capture_tiles_layout_?3:experiment?2:1;
                cell(BtnKind::EffectRate,"Neural rate",0,cells);
                if(experiment) cell(BtnKind::Prediction,"Prediction",1,cells);
                if(capture_tiles_layout_) cell(BtnKind::RefineTiles,"Tiles",2,3);
            }
        } else add(BtnKind::PinApp,"Pin App",0,inner_w);
        y_footer_=y+31;
        panel_h_=y_footer_+26;
    }

    static constexpr int kGrab=0x4847;
    bool grab_bound_=false;
    void bind_grab(bool enable) {
        if(enable==grab_bound_) return;
        if(enable) {
            grab_bound_=RegisterHotKey(hwnd_,kGrab,MOD_CONTROL|MOD_ALT|MOD_NOREPEAT,'G')!=FALSE;
            if(!grab_bound_) std::fprintf(stderr,"HexEn: Ctrl+Alt+G unavailable (%lu)\n",GetLastError());
        } else {
            UnregisterHotKey(hwnd_,kGrab);
            grab_bound_=false;
        }
    }
    bool grab_safe(POINT pt) const {
        const int i=hit_test(pt);
        // A modal sheet covers the entire panel with a click-away backdrop.
        return i<0 || (dashboard() && sheet_ && buttons_[i].text=="Dismiss");
    }
    POINT grab_point() const {
        // Land on the title or drag strip, away from switches and the close button.
        const int y=dashboard()?MulDiv(panel_h_,mini_mode_ ? 22 : 26,logical_h_):
                    mini_mode_ ? panel_h_/2 : grip_top+grip_h/2;
        int best=0,run=0,x=-1;
        for(int i=0;i<panel_w_;++i) {
            run=grab_safe({i,y}) ? run+1 : 0;
            if(run>best) { best=run; x=i-run/2; }
        }
        return {x,y};
    }
    void grab_cursor() {
        if(!grab_bound_ || !visible_ || !IsWindowVisible(hwnd_) || IsIconic(hwnd_) || GetCapture()) return;
        for(int key:{VK_LBUTTON,VK_RBUTTON,VK_MBUTTON,VK_XBUTTON1,VK_XBUTTON2})
            if(GetAsyncKeyState(key)&0x8000) return;
        UpdateWindow(hwnd_);
        POINT pt=grab_point();
        RECT clip{};
        if(pt.x<0 || !grab_safe(pt) || !ClientToScreen(hwnd_,&pt) || !GetClipCursor(&clip) ||
           !PtInRect(&clip,pt) || WindowFromPoint(pt)!=hwnd_) return;
        SetCursorPos(pt.x,pt.y);
    }

    int hit_test(POINT pt) const {
        for (int i = 0; i < int(buttons_.size()); ++i) {
            if (buttons_[i].kind==BtnKind::Raise && !parked_) continue;
            if (PtInRect(&buttons_[size_t(i)].rc, pt)) return i;
        }
        return -1;
    }

    foveated::Grid grid(int graph) const {
        for (const auto& p:presets_) if (p.pass1_idx==graph) return p.grid;
        return {};
    }

    foveated::Plan preview_pair(int idx,foveated::Settings s,int mode) const {
        s.enabled=true;
        s.pair=static_cast<foveated::Pair>(mode);
        const auto ref=grid(presets_[idx].pass1_idx);
        const int w=capture_width_>0 ? capture_width_ : ref.w;
        const int h=capture_height_>0 ? capture_height_ : ref.h;
        return foveated::plan_pair(presets_,[this](int i){return grid(i);},idx,w,h,s,
                                   hooks_.get_sync && hooks_.get_sync());
    }

    bool view_available(int idx,foveated::Settings s,const Button& b) const {
        if (!b.param) return true;
        if (!s.enabled) return false;
        if (b.param==1) return true;
        if (idx<0 || idx>=int(presets_.size()) || !presets_[idx].is_2x) return false;
        auto plan=preview_pair(idx,s,int(s.pair));
        return b.kind==BtnKind::PreviewInput ? plan.active() : plan.second.warped();
    }

    bool async_1x_allowed() const {
        return !hooks_.allow_async_1x || hooks_.allow_async_1x();
    }

    bool pair_available(int idx,foveated::Settings s,int mode) const {
        if (mode && (!hooks_.get_sync || !hooks_.get_sync()) &&
            !foveated::first_only(static_cast<foveated::Pair>(mode))) return false;
        return !mode || idx<0 || idx>=int(presets_.size()) || !presets_[idx].is_2x ||
            preview_pair(idx,s,mode).active();
    }

    std::wstring pair_hint(int idx,foveated::Settings s) const {
        if (hover_idx_<0 || hover_idx_>=int(buttons_.size())) return {};
        const auto& b=buttons_[hover_idx_];
        if (b.kind==BtnKind::SingleMode) {
            const bool a1x = async_1x_allowed();
            return b.param==int(foveated::Single::Super640)
                ? (a1x ? L"1x 640   /   800x450 effective center on native 640 filter"
                       : L"Sync 1x 640   /   800x450 effective center on native 640 filter")
                : b.param
                    ? (a1x ? L"1x 448 or 512   /   limits center to protect edges"
                           : L"Sync 1x 448 or 512   /   limits center to protect edges")
                    : (a1x ? L"1x   /   use the next smaller compatible grid (e.g. 640 > 512)"
                           : L"Sync 1x   /   use the next smaller compatible grid");
        }
        if (b.kind==BtnKind::ResetFocus) return L"Reset center and views, keeping grid choices";
        if (b.kind!=BtnKind::PairMode) return {};
        if (!b.param) return L"Use uniform sampling for every 2x preset";
        if ((!hooks_.get_sync || !hooks_.get_sync()) && !foveated::first_only(static_cast<foveated::Pair>(b.param)))
            return L"Both passes need Sync. Async keeps pass 2 uniform.";
        if (idx<0 || idx>=int(presets_.size()) || !presets_[idx].is_2x)
            return L"Choose a 2x preset to try these controls";
        if (b.param==int(foveated::Pair::Dense) && (s.width>65 || s.height>65))
            return L"Dense needs both center dimensions at 65% or less";
        auto plan=preview_pair(idx,s,b.param);
        if (!plan.active()) return L"No compatible grid for this mode and preset";
        auto width=[&](int i){return std::to_wstring(grid(i).w);};
        return L"Try  "+width(plan.first.graph)+L" > "+width(plan.second.graph)+
            L"      Center  "+width(plan.first.density)+L" > "+
            width(plan.second.warped()?plan.second.density:plan.second.graph);
    }

    void handle_click(int idx) {
        if (idx < 0 || idx >= int(buttons_.size())) return;
        const auto b = buttons_[size_t(idx)];
        switch (b.kind) {
            case BtnKind::Dashboard: classic_=false;page_=BtnKind::Presets;reflow();return;
            case BtnKind::Navigate: {
                auto action=navigation_.at(b.param);
                action();
                last_paint_sig_.clear();
                repaint();
                return;
            }
            case BtnKind::InputHistory:
                if(b.param==history_map) { history_map_visible_=!history_map_visible_; reflow(); return; }
                if(hooks_.get_history && hooks_.set_history) {
                    const int idx=hooks_.get_preset ? hooks_.get_preset() : -1;
                    if(idx>=0 && idx<int(presets_.size()) && presets_[idx].is_tile_ref) break;
                    auto [mode,mix]=hooks_.get_history();
                    if(mode<0) break;
                    if(b.param==history_toggle) mode=hooks_.history_lab ? (mode+1)%7 : (mode?0:4);
                    else if(b.param==history_cycle) mix=mix>=100 ? 25 : 25*(mix/25+1);
                    else if(b.param>0) {
                        if(mix==b.param) break;
                        mix=b.param;
                    }
                    // A reset republishes the unchanged settings with a new epoch.
                    hooks_.set_history(mode,mix);
                }
                break;
            case BtnKind::Close:
                show(false);
                if (hooks_.on_hide) hooks_.on_hide();
                break;
            case BtnKind::ToggleMini: {
                const bool nm = !mini_mode_;
                set_mini_mode(nm);
                if (hooks_.set_mini) hooks_.set_mini(nm);
                return;
            }
            case BtnKind::HideLens:
                if(!(folded_&1)) toggle_strip(1);
                return;
            case BtnKind::FoldStrip:
                toggle_strip(b.param,true);
                return;
            case BtnKind::Raise:
                raise_panel();
                return;
            case BtnKind::DockLens:
                lens_.set_docked(!lens_.docked);
                reflow();
                return;
            case BtnKind::Compact:
                toggle_compact();
                return;
            case BtnKind::StepPreset:
                if (hooks_.set_preset && hooks_.get_preset && !presets_.empty()) {
                    const int n = int(presets_.size());
                    const int cur = hooks_.get_preset();
                    int nxt = (cur + b.param + n) % n;
                    for (int step = 0; step < n; ++step) {
                        if (!presets_[size_t(nxt)].ui_hidden) break;
                        nxt = (nxt + (b.param >= 0 ? 1 : -1) + n) % n;
                    }
                    hooks_.set_preset(nxt);
                }
                break;
            case BtnKind::CurrentPreset:
            case BtnKind::Presets:
            case BtnKind::Models:
            case BtnKind::Image:
            case BtnKind::Tools:
            case BtnKind::Fovea:
            case BtnKind::Capture: {
                const bool was_compact=compact_;
                compact_=false;
                const auto next=b.kind==BtnKind::CurrentPreset || (b.kind==BtnKind::Models && page_==b.kind)
                    ? BtnKind::Presets : b.kind;
                if (!was_compact && page_==next) return;
                if (next==BtnKind::Models)
                    model_page_=(hooks_.get_family ? hooks_.get_family() : 0)/models_per_page;
                page_=next;
                if (was_compact && hooks_.set_compact) hooks_.set_compact(false);
                reflow();
                return;
            }
            case BtnKind::WindowInterval:
                if (hooks_.set_wgc_policy) hooks_.set_wgc_policy(b.param);
                break;
            case BtnKind::FrameGen:
                if(!hooks_.can_frame_gen || hooks_.can_frame_gen()) hooks_.toggle_frame_gen();
                break;
            case BtnKind::RefineTiles:
                if(tiles_available()) hooks_.toggle_tiles();
                break;
            case BtnKind::Prediction:
                hooks_.toggle_prediction();
                break;
            case BtnKind::EffectRate:
                hooks_.cycle_rate();
                reflow();
                return;
            case BtnKind::Output:
                if(!hooks_.can_auto_output || hooks_.can_auto_output()) hooks_.toggle_output();
                break;
            case BtnKind::StallRefresh:
                hooks_.set_stall(!hooks_.get_stall());
                break;
            case BtnKind::CaptureAction:
                if (hooks_.capture) hooks_.capture(HexEnTray::Action(b.param));
                break;
            case BtnKind::Slider:
                if (b.param>=5 && b.param<=8 && hooks_.get_foveation) pending_focus_=hooks_.get_foveation();
                drag_=idx;
                SetCapture(hwnd_);
                return;
            case BtnKind::SingleMode:
            case BtnKind::PairMode:
            case BtnKind::Foveation:
            case BtnKind::PreviewInput:
            case BtnKind::Outline:
            case BtnKind::ResetFocus:
                if (hooks_.get_foveation && hooks_.set_foveation) {
                    auto s=hooks_.get_foveation();
                    if (b.kind==BtnKind::Foveation) {
                        s.enabled=!s.enabled;
                        if (!s.enabled) s.outline=s.preview=false;
                    } else if (b.kind==BtnKind::SingleMode) {
                        s.single=static_cast<foveated::Single>(b.param);
                    } else if (b.kind==BtnKind::PairMode) {
                        if (!pair_available(hooks_.get_preset ? hooks_.get_preset() : 0,s,b.param)) break;
                        s.pair=static_cast<foveated::Pair>(b.param);
                    } else if (b.kind==BtnKind::ResetFocus) {
                        const auto previous=s;
                        s=foveated::Settings{previous.enabled};
                        s.pair=previous.pair;
                        s.single=previous.single;
                    }
                    else if (s.enabled) {
                        const int current=hooks_.get_preset ? hooks_.get_preset() : -1;
                        if (!view_available(current,s,b)) break;
                        if (b.kind==BtnKind::PreviewInput) s.preview=uint8_t(b.param);
                        else s.outline=uint8_t(b.param);
                    }
                    hooks_.set_foveation(s);
                    if (hooks_.save_settings && (b.kind==BtnKind::Foveation || b.kind==BtnKind::SingleMode || b.kind==BtnKind::PairMode || b.kind==BtnKind::ResetFocus))
                        hooks_.save_settings();
                }
                break;
            case BtnKind::StoreImage:
                if (hooks_.get_image) {
                    stored_image_=hooks_.get_image();
                    if (hooks_.get_nr_tone) stored_tone_ = hooks_.get_nr_tone();
                    if (hooks_.get_nr_structure) stored_structure_ = hooks_.get_nr_structure();
                    have_stored_image_=true;
                }
                break;
            case BtnKind::RestoreImage:
            case BtnKind::ResetImage:
                if (hooks_.set_image && hooks_.get_image) {
                    if (b.kind==BtnKind::ResetImage) {
                        hooks_.set_image({});
                        if (hooks_.reset_image_extras) hooks_.reset_image_extras();
                    } else if (have_stored_image_) {
                        auto old=hooks_.get_image();
                        hooks_.set_image(stored_image_);
                        stored_image_=old;
                        if (hooks_.get_nr_tone && hooks_.set_nr_tone) {
                            const int old_t = hooks_.get_nr_tone();
                            hooks_.set_nr_tone(stored_tone_);
                            stored_tone_ = old_t;
                        }
                        if (hooks_.get_nr_structure && hooks_.set_nr_structure) {
                            const int old_s = hooks_.get_nr_structure();
                            hooks_.set_nr_structure(stored_structure_);
                            stored_structure_ = old_s;
                        }
                    }
                    if (hooks_.save_settings) hooks_.save_settings();
                } else if (b.kind==BtnKind::ResetImage && hooks_.reset_image_extras) {
                    hooks_.reset_image_extras();
                    if (hooks_.save_settings) hooks_.save_settings();
                }
                break;
            case BtnKind::ModelPage:
                model_page_+=b.param;
                reflow();
                return;
            case BtnKind::Family:
                if (hooks_.set_family) hooks_.set_family(b.param);
                page_=BtnKind::Presets;
                reflow();
                break;
            case BtnKind::Preset:
                if (hooks_.set_preset) hooks_.set_preset(b.param);
                break;
            case BtnKind::ToggleEnabled:
                if (hooks_.get_enabled && hooks_.set_enabled) hooks_.set_enabled(!hooks_.get_enabled());
                break;
            case BtnKind::ToggleSync:
                if (hooks_.get_sync && hooks_.set_sync) hooks_.set_sync(!hooks_.get_sync());
                if (page_==BtnKind::Capture) reflow();
                break;
            case BtnKind::ToggleDeadline: {
                const int hz = hooks_.get_deadline();
                if (hz) last_deadline_hz_ = hz;
                hooks_.set_deadline(hz ? 0 : last_deadline_hz_);
                break;
            }
            case BtnKind::DeadlineRate: {
                const int hz = hooks_.get_deadline();
                last_deadline_hz_ = overlay_extras::next_deadline_hz(hz ? hz : last_deadline_hz_);
                hooks_.set_deadline(last_deadline_hz_);
                break;
            }
            case BtnKind::ToggleNative:
                if (hooks_.get_native && hooks_.set_native) hooks_.set_native(!hooks_.get_native());
                break;
            case BtnKind::CycleBoost:
                if (hooks_.cycle_boost) hooks_.cycle_boost();
                break;
            case BtnKind::CycleSplit:
                if (hooks_.cycle_split) hooks_.cycle_split();
                break;
            case BtnKind::ToggleAuto:
                if (hooks_.get_auto_preset && hooks_.set_auto_preset)
                    hooks_.set_auto_preset(!hooks_.get_auto_preset());
                break;
            case BtnKind::ShareCpu:
                if (hooks_.get_share_cpu && hooks_.set_share_cpu) hooks_.set_share_cpu(!hooks_.get_share_cpu());
                break;
            case BtnKind::ToggleLocalMotion:
                if (hooks_.get_local_motion && hooks_.set_local_motion) hooks_.set_local_motion(!hooks_.get_local_motion());
                break;
            case BtnKind::ToggleDirectDrive:
                if (hooks_.get_direct_drive && hooks_.set_direct_drive) hooks_.set_direct_drive(!hooks_.get_direct_drive());
                break;
            case BtnKind::ToggleHudGuard:
                if (hooks_.get_hud_guard && hooks_.set_hud_guard)
                    hooks_.set_hud_guard(!hooks_.get_hud_guard());
                break;
            case BtnKind::CycleHdr:
                if (hooks_.cycle_hdr_mode && (!hooks_.can_hdr || hooks_.can_hdr())) hooks_.cycle_hdr_mode();
                break;
            case BtnKind::CycleWhitePoint:
                if (hooks_.cycle_white_point) hooks_.cycle_white_point();
                break;
            case BtnKind::CycleSurfaceLock:
                if (hooks_.cycle_surface_lock) hooks_.cycle_surface_lock();
                break;
            case BtnKind::CycleXray:
                if (hooks_.cycle_xray) hooks_.cycle_xray();
                break;
            case BtnKind::SnapPng:
                if (hooks_.trigger_snapshot) hooks_.trigger_snapshot();
                break;
            case BtnKind::PinApp:
                if (hooks_.toggle_pin_app) hooks_.toggle_pin_app();
                break;
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    static int slider_max(int param,foveated::Settings s) {
        if (param==9 || param==10 || param==11) return 135;
        if (param>=7) return foveated::Settings::limit(param==7?s.width:s.height);
        if (param>=5) return 75;
        return param==0 || param==4 ? 100 : 150;
    }
    static int slider_min(int param,int hi) {
        if (param==9) return 75;
        if (param==10 || param==11) return 50;
        return param>=7 ? -hi : param>=5 ? 20 : param==0 ? 10 : 0;
    }
    int track_left(const Button& b) const { if(dashboard()) return b.rc.left; return b.rc.left + (((b.param>=5 && b.param<=8) || b.param==10 || b.param==11) ? 62 : compact_ ? 66 : 112); }
    void update_drag(int x) {
        if (drag_<0 || drag_>=int(buttons_.size())) return;
        const auto& b=buttons_[size_t(drag_)];
        const int left=track_left(b), width=std::max(1,int(b.rc.right)-(dashboard()?0:48)-left);
        const int hi=slider_max(b.param,pending_focus_), minval=slider_min(b.param,hi);
        apply_slider(b,minval+MulDiv(std::clamp(x-left,0,width),hi-minval,width));
    }
    void reset_slider(int i) {
        if (drag_>=0 || i<0 || i>=int(buttons_.size())) return;
        const auto& b=buttons_[i];
        if (b.kind!=BtnKind::Slider) return;
        if (b.param>=5 && b.param<=8 && hooks_.get_foveation) pending_focus_=hooks_.get_foveation();
        constexpr int defaults[]={100,100,100,100,0,60,60,0,0,100,100,100};
        apply_slider(b,defaults[b.param]);
        if (b.param>=5 && b.param<=8 && hooks_.set_foveation) hooks_.set_foveation(pending_focus_);
        if (hooks_.save_settings) hooks_.save_settings();
    }
    void apply_slider(const Button& b,int value) {
        if (!b.param) {
            if (hooks_.preview_strength) hooks_.preview_strength(value);
            else if (hooks_.set_strength) hooks_.set_strength(value);
        } else if (b.param==9) {
            if (hooks_.set_white_point_pct) hooks_.set_white_point_pct(value);
        } else if (b.param==10) {
            if (hooks_.set_nr_tone) hooks_.set_nr_tone(value);
        } else if (b.param==11) {
            if (hooks_.set_nr_structure) hooks_.set_nr_structure(value);
        } else if (b.param>=5 && b.param<=8) {
            if (b.param==5) pending_focus_.width=value;
            if (b.param==6) pending_focus_.height=value;
            if (b.param==7) pending_focus_.x=value;
            if (b.param==8) pending_focus_.y=value;
            pending_focus_.normalize();
        } else if (hooks_.get_image && hooks_.set_image) {
            auto t=hooks_.get_image();
            if (b.param==1) t.lighting=uint8_t(value);
            if (b.param==2) t.color=uint8_t(value);
            if (b.param==3) t.detail=uint8_t(value);
            if (b.param==4) t.highlights=uint8_t(value);
            hooks_.set_image(t);
        }
        InvalidateRect(hwnd_,nullptr,FALSE);
    }
    void finish_drag() {
        if (drag_<0) return;
        // Publish the new sampling tables once, on release, to avoid clearing
        // the temporal history on every mouse move.
        if (drag_<int(buttons_.size()) && buttons_[drag_].param>=5 && buttons_[drag_].param<=8 && hooks_.set_foveation)
            hooks_.set_foveation(pending_focus_);
        cancel_drag();
        if (hooks_.save_settings) hooks_.save_settings();
    }

    static std::wstring to_wide(const std::string& s) {
        if (s.empty()) return {};
        int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), nullptr, 0);
        std::wstring w(size_t(std::max(0, n)), L'\0');
        if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), w.data(), n);
        return w;
    }

    // Recessed LCDs and raised, chamfered metal keys share a one-pixel bevel.
    static void keycap(HDC dc,RECT box,COLORREF base,COLORREF rim,bool inset=false) {
        auto tone=[&](int lift) {
            return RGB(std::clamp(GetRValue(base)+lift,0,255),std::clamp(GetGValue(base)+lift,0,255),
                       std::clamp(GetBValue(base)+lift,0,255));
        };
        auto paint=[&](RECT r,COLORREF color) {
            SetDCBrushColor(dc,color);
            FillRect(dc,&r,static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        };
        paint(box,RGB(5,8,16));
        InflateRect(&box,-1,-1);
        const int x=box.left,y=box.top,r=box.right,b=box.bottom;
        paint(box,inset?RGB(88,103,126):tone(-16));
        paint({x,y,r-1,b-1},inset?RGB(3,6,9):rim);
        paint({x+1,y+1,r-1,b-1},base);
        if(!inset) {
            paint({x+1,y+1,r-1,y+2},tone(45));
            paint({x+1,y+2,r-1,y+4},tone(24));
            paint({x+1,y+4,r-1,(y+b)/2},tone(13));
            paint({x+1,b-3,r-1,b-1},tone(-8));
        }
    }
    static void fill_round(HDC dc, const RECT& r, int rad, COLORREF fill, COLORREF border) {
        HBRUSH br = CreateSolidBrush(fill);
        HPEN pen = CreatePen(PS_SOLID, 1, border);
        HGDIOBJ ob = SelectObject(dc, br);
        HGDIOBJ op = SelectObject(dc, pen);
        RoundRect(dc, r.left, r.top, r.right, r.bottom, rad, rad);
        SelectObject(dc, ob);
        SelectObject(dc, op);
        DeleteObject(br);
        DeleteObject(pen);
    }

    std::string build_paint_signature() const {
        const PanelTelemetry tel = hooks_.get_telemetry ? hooks_.get_telemetry() : PanelTelemetry{};
        const bool is_on = hooks_.get_enabled ? hooks_.get_enabled() : true;
        const bool is_sync = hooks_.get_sync ? hooks_.get_sync() : false;
        const bool is_nat = hooks_.get_native ? hooks_.get_native() : false;
        const int cur_p = hooks_.get_preset ? hooks_.get_preset() : 0;
        const int cur_f = hooks_.get_family ? hooks_.get_family() : 0;
        const int split_m = hooks_.get_split ? hooks_.get_split() : 0;
        const int str_pct = hooks_.get_strength ? hooks_.get_strength() : 100;
        const float bst = hooks_.get_boost ? hooks_.get_boost() : 1.0f;
        const bool is_auto = hooks_.get_auto_preset ? hooks_.get_auto_preset() : false;
        const bool is_hud = hooks_.get_hud_guard ? hooks_.get_hud_guard() : false;
        const int xray_m = hooks_.get_xray ? hooks_.get_xray() : 0;

        char buf[640];
        if (tel.fps < 0.05 && is_on && !tel.family_switching) {
            std::snprintf(buf, sizeof(buf),
                          "IDLE|%d|%.1f|%.1f|%.2f|%.1f|%.1f|%d|%d|%d|%d|%d|%d|%d|%.2f|%d|%d|%d|%d|%d|%d|%d|%d|%s|%s|%s|%s",
                          int(mini_mode_), tel.npu_ms, tel.npu_hz, tel.active_tops, tel.npu_watts, tel.soc_watts,
                          int(is_on), int(is_sync), int(is_nat), cur_p, cur_f, split_m, str_pct, bst, hover_idx_,
                          int(tel.is_dxgi), int(tel.zero_copy_ion), int(tel.family_switching),
                          int(is_auto), int(is_hud), xray_m, int(tel.current_app_pinned),
                          tel.header_title.c_str(), tel.model_title.c_str(),
                          tel.current_app_exe.c_str(), tel.toast_text.c_str());
        } else {
            std::snprintf(buf, sizeof(buf),
                          "RUN|%d|%.1f|%.1f|%.1f|%.1f|%.2f|%.1f|%.1f|%d|%d|%d|%d|%d|%d|%d|%.2f|%d|%d|%d|%d|%d|%d|%d|%d|%s|%s|%s|%s",
                          int(mini_mode_), tel.fps, tel.npu_ms, tel.total_ms, tel.npu_hz, tel.active_tops,
                          tel.npu_watts, tel.soc_watts, int(is_on), int(is_sync), int(is_nat),
                          cur_p, cur_f, split_m, str_pct, bst, hover_idx_,
                          int(tel.is_dxgi), int(tel.zero_copy_ion), int(tel.family_switching),
                          int(is_auto), int(is_hud), xray_m, int(tel.current_app_pinned),
                          tel.header_title.c_str(), tel.model_title.c_str(),
                          tel.current_app_exe.c_str(), tel.toast_text.c_str());
        }
        if (mini_mode_ && tel.capture_denied) return std::string(buf) + "|wait";
        std::string signature(buf);
        signature+="|fold"+std::to_string(folded_)+std::to_string(lens_.scale)+std::to_string(lens_.docked);
        if (hooks_.calibrated && hooks_.calibrated()) signature+="|cal";
        signature+="|fov"+std::to_string(tel.foveated_preset)+tel.pair_grids+tel.pair_center+tel.protected_center;
        if (hooks_.get_foveation) {
            auto s=hooks_.get_foveation();
            signature+="|"+std::to_string(int(s.pair))+std::to_string(int(s.single))+std::to_string(s.enabled)+
                std::to_string(s.preview)+std::to_string(s.outline)+std::to_string(s.width)+
                std::to_string(s.height)+"|"+std::to_string(s.x)+"|"+std::to_string(s.y);
        }
        signature += "|" + tel.capture_status + "|" + tel.pipeline_renderer + (tel.framewarp_filling ? "|fw" : "");
        signature+="|page"+std::to_string(int(page_))+"|"+std::to_string(model_page_);
        if (!mini_mode_ && (compact_ || page_==BtnKind::Tools) && hooks_.get_history) {
            const auto p=hooks_.get_history();
            signature+="|h"+std::to_string(p.first)+"."+std::to_string(p.second);
            if(!compact_ && history_map_visible_) signature+="|map"+std::to_string(GetTickCount64()/250);
        }
        if (page_==BtnKind::Tools && !compact_ && !mini_mode_)
            signature+="|"+std::to_string(int(tel.fresh_hz+.5))+"|"+std::to_string(int(tel.suppressed_pct*10+.5))+
                "|"+std::to_string(tel.width)+"x"+std::to_string(tel.height)+
                "|"+std::to_string(int(tel.sustained_tops*100+.5))+
                "|"+tel.arch_badge+"|t"+std::to_string(tel.thermal_state)+"|ts"+std::to_string(int(tel.thermal_sync_mode))+"|tsd"+std::to_string(int(tel.thermal_stride_active))+"|es"+std::to_string(int(tel.effective_share_cpu));
        if (page_==BtnKind::Capture && !compact_) signature += tel.capture_detail + tel.capture_target + tel.capture_error + std::to_string(tel.capture_mode)+std::to_string(tel.wgc_policy);
        if (page_==BtnKind::Capture && hooks_.get_stall && hooks_.get_stall()) signature+="|stall";
        if(hooks_.can_auto_output && !hooks_.can_auto_output()) signature+="|limited";
        if(hooks_.can_frame_gen && !hooks_.can_frame_gen()) signature+="|noSyncGen";
        if(hooks_.can_framewarp && hooks_.can_framewarp())
            signature+=hooks_.framewarp()?"|warpAuto":"|warpOff";
        if(capture_tiles_layout_ && hooks_.refine_tiles && hooks_.refine_tiles()) signature+="|tileNet";
        if(hooks_.can_hdr && !hooks_.can_hdr()) signature+="|noHDR";
        if (page_==BtnKind::Capture && hooks_.sync_frame_gen && hooks_.sync_frame_gen()) signature+="|syncgen";
        if (page_==BtnKind::Capture && hooks_.predict_effect && hooks_.predict_effect()) signature+="|predict";
        if (dashboard()) {
            signature+=tel.capture_status+tel.capture_detail+tel.capture_target+tel.capture_error;
            signature+="|d"+std::to_string(tab_)+"."+std::to_string(int(selected_))+"."+std::to_string(sheet_)+"."+
                std::to_string(int(expanded_))+"."+std::to_string(img_sub_)+"."+std::to_string(qual_sub_)+"."+
                std::to_string(sys_sub_)+"."+std::to_string(diag_sub_)+"."+std::to_string(int(have_stored_image_))+
                "|cm"+std::to_string(tel.capture_mode)+"."+std::to_string(tel.wgc_policy)+
                "|th"+std::to_string(tel.thermal_state)+"."+std::to_string(int(tel.thermal_sync_mode))+
                "."+std::to_string(int(tel.thermal_stride_active))+
                "|st"+std::to_string(int(tel.sustained_tops*100+.5));
            if(hooks_.get_history) {
                const auto hp=hooks_.get_history();
                signature+="|dh"+std::to_string(hp.first)+"."+std::to_string(hp.second);
                if(selected_==Step::Metrics && diag_sub_==1 && hooks_.history_map && hp.first>0 && hp.second>0)
                    signature+="|dmap"+std::to_string(GetTickCount64()/250);
            }
            if(hooks_.get_stall && hooks_.get_stall()) signature+="|stall";
            if(hooks_.get_cooperation) signature+="|coop"+std::to_string(hooks_.get_cooperation())+
                (hooks_.cooperation_active && hooks_.cooperation_active() ? "1" : "0");
            if(hooks_.predict_effect && hooks_.predict_effect()) signature+="|predict";
            if(hooks_.sync_frame_gen && hooks_.sync_frame_gen()) signature+="|syncgen";
            if(hooks_.refine_tiles && hooks_.refine_tiles()) signature+="|tiles";
            if(hooks_.active_output)signature+=hooks_.active_output();
        }
        if ((dashboard() || page_==BtnKind::Capture) && hooks_.output) {
            signature+=std::string("|out")+hexen::output_name(hooks_.output());
            if (hooks_.active_output) signature+=hooks_.active_output();
            if (hooks_.effect_rate) signature+=hexen::update_label(hooks_.effect_rate());
            signature+="|fresh"+std::to_string(int(tel.fresh_hz+.5));
        }
        if (hooks_.get_image && !mini_mode_) {
            auto t=hooks_.get_image();
            signature += "|" + std::to_string(t.lighting) + "|" + std::to_string(t.color) +
                         "|" + std::to_string(t.detail) + "|" + std::to_string(t.highlights);
        }
        if (!mini_mode_) {
            const int sl = hooks_.get_surface_lock ? hooks_.get_surface_lock() : 1;
            const auto wp = hooks_.get_white_point ? hooks_.get_white_point() : std::pair<int,int>{0, 100};
            const int hm = hooks_.get_hdr_mode ? hooks_.get_hdr_mode() : 0;
            const int nt = hooks_.get_nr_tone ? hooks_.get_nr_tone() : 100;
            const int ns = hooks_.get_nr_structure ? hooks_.get_nr_structure() : 100;
            signature += "|sl" + std::to_string(sl) + "|wp" + std::to_string(wp.first) + "." +
                         std::to_string(wp.second) + "." + std::to_string(tel.effective_white_point_pct) + "." +
                         std::to_string(tel.effective_white_point_milli) +
                         "|nr" + std::to_string(nt) + "." + std::to_string(ns) +
                         "|hdr" + std::to_string(hm) + "." + std::to_string(int(tel.hdr_active)) + "." +
                         std::to_string(int(tel.os_hdr_enabled)) + "." + std::to_string(tel.sdr_white_nits);
        }
        if (!mini_mode_ && hooks_.get_share_cpu && hooks_.get_share_cpu()) signature += "|share";
        if (!mini_mode_ && hooks_.get_local_motion)
            signature += hooks_.get_local_motion() ? "|local" : "|global";
        if (!mini_mode_ && hooks_.get_direct_drive)
            signature += hooks_.get_direct_drive() ? "|dd1" : "|dd0";
        if (!mini_mode_ && hooks_.get_deadline)
            return signature + (tel.capture_denied ? "|wait|" : "|") +
                   std::to_string(tel.hwinfo_sources) + "|" + std::to_string(tel.ac) + "|" + std::to_string(tel.battery) + "|" + std::to_string(hooks_.get_deadline()) + "|" +
                   std::to_string(int(tel.deadline_state));
        return signature;
    }

    void paint(HDC screen_dc) {
        if(dashboard()){paint_dashboard(screen_dc);return;}
        HDC dc = CreateCompatibleDC(screen_dc);
        HBITMAP bmp = CreateCompatibleBitmap(screen_dc, panel_w_, panel_h_);
        HGDIOBJ old_bmp = SelectObject(dc, bmp);

        const PanelTelemetry tel = hooks_.get_telemetry ? hooks_.get_telemetry() : PanelTelemetry{};
        const bool is_on = hooks_.get_enabled ? hooks_.get_enabled() : true;
        const bool is_sync = hooks_.get_sync ? hooks_.get_sync() : false;
        const bool is_nat = hooks_.get_native ? hooks_.get_native() : false;
        const int cur_p = hooks_.get_preset ? hooks_.get_preset() : 0;
        const int cur_f = hooks_.get_family ? hooks_.get_family() : 0;
        const int split_m = hooks_.get_split ? hooks_.get_split() : 0;
        const int str_pct = hooks_.get_strength ? hooks_.get_strength() : 100;
        const float bst = hooks_.get_boost ? hooks_.get_boost() : 1.0f;
        const bool is_auto = hooks_.get_auto_preset ? hooks_.get_auto_preset() : false;
        const bool is_hud = hooks_.get_hud_guard ? hooks_.get_hud_guard() : false;
        const int xray_m = hooks_.get_xray ? hooks_.get_xray() : 0;

        std::string active_lbl = tel.model_title;
        std::string active_short = tel.model_title;
        bool active_is_2x = false;
        if (cur_p >= 0 && cur_p < int(presets_.size())) {
            active_lbl = presets_[size_t(cur_p)].label;
            active_short = presets_[size_t(cur_p)].short_label;
            active_is_2x = presets_[size_t(cur_p)].is_2x;
            if (auto arrow=active_lbl.find("->"); arrow!=std::string::npos)
                active_lbl.replace(arrow,2," \xe2\x86\x92 ");
            if (active_is_2x && active_lbl.size()>=4 && active_lbl.compare(active_lbl.size()-4,4," 2x)")==0)
                active_lbl.erase(active_lbl.size()-4,3);
        }

        const bool tiled = cur_p >= 0 && cur_p < int(presets_.size()) && presets_[size_t(cur_p)].is_tile_ref;
        const auto history=hooks_.get_history ? hooks_.get_history() : std::pair<int,int>{-1,0};
        const bool history_available=!tiled && history.first>=0 && !tel.family_switching;
        const bool history_on=history_available && history.first>0 && history.second>0;
        auto focus=hooks_.get_foveation ? hooks_.get_foveation() : foveated::Settings{};
        if (page_==BtnKind::Fovea && drag_>=0 && drag_<int(buttons_.size()) && buttons_[drag_].param>=5 && buttons_[drag_].param<=8)
            focus=pending_focus_;
        capture_width_=tel.width;
        capture_height_=tel.height;
        const bool focused=focus.enabled && !tiled &&
                           (is_sync || (active_is_2x && foveated::first_only(focus.pair))) &&
                           (active_is_2x ? tel.foveated_preset==cur_p && !tel.pair_grids.empty() : tel.pair_grids.empty()) &&
                           tel.foveated_preset>=0 && tel.foveated_preset<int(presets_.size());
        if (focused && active_is_2x) {
            active_lbl=active_short+"  /  "+tel.pair_grids+
                (focus.preview==2 ? "  Pass 2" : focus.preview ? "  Pass 1" : "  Foveated");
            active_short=tel.pair_grids+" FOV";
        } else if (focused) {
            const auto& work=presets_[tel.foveated_preset];
            const bool super_res = (tel.foveated_preset == cur_p);
            active_lbl = super_res
                ? (active_short + "  /  800x450 eff" + (focus.preview ? "    Input" : "  Foveated"))
                : (active_short + "  /  " + work.res_label + (focus.preview ? "    Input" : "  Foveated"));
            active_short = super_res ? (work.short_label + "+ FOV") : (work.short_label + " FOV");
        }
        for (auto pos=active_lbl.find('>');pos!=std::string::npos;pos=active_lbl.find('>',pos+1))
            active_lbl.replace(pos,1," \xe2\x86\x92 ");
        if (mini_mode_) {
            RECT full{0, 0, panel_w_, panel_h_};
            fill_round(dc, full, 10, RGB(18, 22, 30), RGB(72, 88, 116));
            SetBkMode(dc, TRANSPARENT);

            // Live status indicator dot
            const COLORREF dot_col = !is_on ? RGB(230, 88, 96)
                                            : (tel.fps < 0.05 ? RGB(92, 212, 146)
                                                              : (active_is_2x ? RGB(255, 196, 68) : RGB(82, 218, 255)));
            HBRUSH dbr = CreateSolidBrush(dot_col);
            HPEN dpen = CreatePen(PS_SOLID, 1, dot_col);
            HGDIOBJ ob = SelectObject(dc, dbr);
            HGDIOBJ op = SelectObject(dc, dpen);
            Ellipse(dc, 8, 9, 17, 18);
            SelectObject(dc, ob);
            SelectObject(dc, op);
            DeleteObject(dbr);
            DeleteObject(dpen);

            char pill[160];
            if (!tel.toast_text.empty()) {
                std::snprintf(pill, sizeof(pill), "%s", tel.toast_text.c_str());
            } else if (!is_on) {
                std::snprintf(pill, sizeof(pill), "BYPASS | %s", active_short.c_str());
            } else if (tel.capture_denied) {
                std::snprintf(pill, sizeof(pill), "Capture denied - retrying");
            } else if (tel.fps < 0.05 && !tel.capture_status.empty() &&
                       tel.capture_status.find(" - live") == std::string::npos) {
                std::snprintf(pill,sizeof(pill),"%s",tel.capture_status.c_str());
            } else if (tel.fps < 0.05) {
                if (tel.npu_watts >= 0.0) {
                    std::snprintf(pill, sizeof(pill), "IDLE | %s | %.1fW", active_short.c_str(), tel.npu_watts);
                } else {
                    std::snprintf(pill, sizeof(pill), "IDLE | %s", active_short.c_str());
                }
            } else if (tel.npu_watts >= 0.0 && tel.active_tops > 0.05) {
                std::snprintf(pill, sizeof(pill), "%s %.0fHz %.1fT %.1fW",
                              active_short.c_str(),
                              tel.npu_hz,
                              tel.active_tops, tel.npu_watts);
            } else if (tel.active_tops > 0.05) {
                std::snprintf(pill, sizeof(pill), "%s | %.0fHz | %.1fT",
                              active_short.c_str(),
                              tel.npu_hz,
                              tel.active_tops);
            } else {
                std::snprintf(pill, sizeof(pill), "%s | %.0f FPS | %.1fms",
                              active_short.c_str(), tel.fps, tel.npu_ms);
            }
            SelectObject(dc, font_small_);
            SetTextColor(dc, !tel.toast_text.empty() ? RGB(130, 245, 185) : RGB(225, 236, 250));
            RECT pt{22, 3, 212, 25};
            std::wstring wp = to_wide(pill);
            DrawTextW(dc, wp.c_str(), -1, &pt, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

            if (!buttons_.empty()) {
                const bool hov = (hover_idx_ == 0);
                fill_round(dc, buttons_[0].rc, 5,
                           hov ? RGB(48, 72, 102) : RGB(30, 40, 56),
                           hov ? RGB(110, 185, 240) : RGB(66, 80, 104));
                SelectObject(dc, font_bold_);
                SetTextColor(dc, RGB(230, 240, 255));
                RECT rbtn = buttons_[0].rc;
                DrawTextW(dc, L"+", -1, &rbtn, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }

            BitBlt(screen_dc, 0, 0, panel_w_, panel_h_, dc, 0, 0, SRCCOPY);
            SelectObject(dc, old_bmp);
            DeleteObject(bmp);
            DeleteDC(dc);
            last_paint_sig_ = build_paint_signature();
            return;
        }

        // Persistent navigation and status. Only the content below the tabs changes.
        RECT full{0,0,panel_w_,panel_h_};
        keycap(dc,full,RGB(27,32,47),RGB(134,152,182));
        RECT chassis{4,4,panel_w_-4,panel_h_-4};
        SetDCBrushColor(dc,RGB(23,28,42));
        FillRect(dc,&chassis,static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        SetBkMode(dc,TRANSPARENT);
        auto text=[&](RECT rc,const std::wstring& value,HFONT font,COLORREF color,UINT align=DT_LEFT) {
            SelectObject(dc,font);
            SetTextColor(dc,color);
            DrawTextW(dc,value.c_str(),-1,&rc,align|DT_VCENTER|DT_SINGLELINE|DT_END_ELLIPSIS|DT_NOPREFIX);
        };
        constexpr COLORREF accent=RGB(115,222,247), muted=RGB(162,180,201);
        auto bar=[&](RECT rc,COLORREF color) {
            SetDCBrushColor(dc,color);
            FillRect(dc,&rc,static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        };
        for(int y=4;y<32;++y) {
            const int z=std::max(0,24-std::abs(y-11)*3);
            bar({4,y,panel_w_-4,y+1},RGB(37+z,46+z,68+z));
        }
        for(int y=7;y<28;y+=3) bar({7,y,compact_?55:61,y+1},RGB(96,113,146));
        bar({9,8,compact_?54:58,27},RGB(14,20,34));
        text({9,6,compact_?54:58,28},L"HexEn",font_title_,is_on?RGB(162,250,122):muted,DT_CENTER);
        bar({5,32,panel_w_-5,33},RGB(7,11,18));
        bar({5,33,panel_w_-5,34},RGB(62,76,99));
        const int mid=panel_w_/2;
        const int grip_mid=grip_top+grip_h/2;
        keycap(dc,{8,grip_top,panel_w_-8,grip_top+grip_h},RGB(38,47,65),RGB(98,117,145));
        const int left_end=parked_?73:15;
        const int right_end=panel_w_-((folded_&1)?15:119);
        const int grip_center=compact_ && !(folded_&1)?(73+right_end)/2:mid;
        const int grip_half=compact_ && !(folded_&1)?29:52;
        for(int y:{grip_mid-5,grip_mid-1,grip_mid+3}) {
            for(auto range:{std::pair{left_end,grip_center-grip_half},std::pair{grip_center+grip_half,right_end}}) {
                bar({range.first,y,range.second,y+1},RGB(12,18,28));
                bar({range.first,y+1,range.second,y+2},RGB(94,111,135));
            }
        }
        text({grip_center-grip_half,grip_top,grip_center+grip_half,grip_top+grip_h},grip_half==29?L"DRAG":L"DRAG TO MOVE",font_display_,RGB(219,233,248),DT_CENTER);
        for(int i=0;i<4;++i) {
            int x=i<2?7:panel_w_-10;
            int y=i%2?panel_h_-13:37+grip_h;
            bar({x,y,x+3,y+3},RGB(84,98,117));
            bar({x,y+1,x+3,y+2},RGB(7,10,15));
        }
        if (!compact_) {
            if (families_.size()<=1) {
                const auto model=families_.empty() ? tel.model_title : families_[0].short_label;
                text({64,4,165,30},to_wide(model),font_body_,muted);
            }
            char stats[192];
            if (tel.family_switching) std::snprintf(stats,sizeof(stats),"Loading model...");
            else if (tel.capture_denied && is_on) std::snprintf(stats,sizeof(stats),"Capture denied. Open Capture to retry.");
            else if (!is_on && lens_.shown()) std::snprintf(stats,sizeof(stats),"Lens only   /   %s   /   Boost 1.75x",
                cur_p>=0 && cur_p<int(presets_.size()) ?
                    presets_[lens_preset(presets_,cur_p)].short_label.c_str() : "Preview");
            else if (!is_on) std::snprintf(stats,sizeof(stats),"Effect paused    /    %s",is_sync?"Sync":"Async");
            else if (tel.fps<.05) std::snprintf(stats,sizeof(stats),"Idle    /    %s%s",tel.capture_status.c_str(),tel.hdr_active?"  HDR":"");
            else {
                const char* ren = !tel.pipeline_renderer.empty() ? tel.pipeline_renderer.c_str()
                                                                 : (tiled || is_sync ? "Sync" : "Async");
                const char* fw_tag = tel.framewarp_filling ? " · FW" : "";
                if (tel.soc_watts >= 0.0) {
                    std::snprintf(stats,sizeof(stats),"%s%s · %.0fHz -> NPU %.1fms -> %.1fms%s · %.1fW",
                                  ren, tel.hdr_active?" HDR":"", tel.fps, tel.npu_ms, tel.total_ms, fw_tag, tel.soc_watts);
                } else {
                    std::snprintf(stats,sizeof(stats),"%s%s · %.0fHz -> NPU %.1fms -> Disp %.1fms%s",
                                  ren, tel.hdr_active?" HDR":"", tel.fps, tel.npu_ms, tel.total_ms, fw_tag);
                }
            }
            keycap(dc,{12,68+grip_h,panel_w_-12,91+grip_h},RGB(5,16,21),0,true);
            text({16,68+grip_h,panel_w_-16,91+grip_h},to_wide(tel.toast_text.empty()?stats:tel.toast_text),
                 font_body_,tel.toast_text.empty()?RGB(147,238,187):RGB(255,201,115),DT_CENTER);
            bar({12,156+grip_h,panel_w_-12,157+grip_h},RGB(58,71,89));
            for(const auto& h:headings_) {
                const int y=h.first+9;
                text({13,h.first,panel_w_-12,h.first+18},h.second,font_bold_,RGB(181,199,220));
                SIZE extent{};
                GetTextExtentPoint32W(dc,h.second,int(wcslen(h.second)),&extent);
                const int start=22+extent.cx;
                if(start<panel_w_-13) {
                    bar({start,y,panel_w_-13,y+1},RGB(53,67,88));
                    bar({start,y+1,panel_w_-13,y+2},RGB(13,19,31));
                }
            }
            if(page_==BtnKind::Models && families_.size()>models_per_page) {
                const int pages=(int(families_.size())+models_per_page-1)/models_per_page;
                text({130,400+grip_h,266,427+grip_h},std::to_wstring(model_page_+1)+L" / "+std::to_wstring(pages),
                     font_body_,muted,DT_CENTER);
            }
            if(page_==BtnKind::Tools && history_map_visible_ && hooks_.history_map) {
                const auto m=history_on ? hooks_.history_map() : std::vector<float>{};
                const int y=info_top_;
                keycap(dc,{12,y,panel_w_-12,y+101},RGB(9,17,26),0,true);
                if(m.size()==48*24) {
                    for(int j=0;j<24;++j) for(int i=0;i<48;++i) {
                        const float v=m[j*48+i];
                        int x=22+i*5,top=y+14+j*3;
                        bar({x,top,x+5,top+3},v<=0 ? RGB(101,46,50) : RGB(30,70+int(176*v),90+int(113*v)));
                    }
                    text({274,y+12,380,y+34},L"High confidence",font_body_,RGB(70,245,198));
                    text({274,y+37,380,y+59},L"Low confidence",font_body_,RGB(107,166,197));
                    text({274,y+62,380,y+84},L"Rejected",font_body_,RGB(252,156,146));
                } else text({20,y,376,y+101},!history_available ? L"History needs a real-time preset" : history_on ? L"Waiting for a frame" : L"Turn on neural history to see confidence",font_body_,muted,DT_CENTER);
            } else if(page_==BtnKind::Tools) {
                // Keep the values in fixed columns as their digit counts change.
                const int y=info_top_;
                keycap(dc,{12,y,panel_w_-12,y+101},RGB(9,17,26),0,true);
                auto reading=[&](int col,int row,const wchar_t* name,const std::string& value,COLORREF color) {
                    const int x=22+col*186, top=y+3+row*19;
                    text({x,top,x+72,top+20},name,font_body_,muted);
                    text({x+72,top,x+165,top+20},to_wide(value),font_body_,color,DT_RIGHT);
                };
                auto number=[](const char* fmt,double value) {
                    char result[48];
                    std::snprintf(result,sizeof(result),fmt,value);
                    return std::string(result);
                };
                constexpr auto green=RGB(154,223,193), white=RGB(215,226,244);
                bar({197,y+8,198,y+93},RGB(44,60,76));
                reading(0,0,L"Fresh",number("%.1f /s",tel.fresh_hz),accent);
                reading(1,0,L"Suppressed",number("%.1f%%",tel.suppressed_pct),accent);
                reading(0,1,L"Inference",number("%.1f Hz",tel.npu_hz),white);
                reading(1,1,L"Compute",number("%.1f TOPS",tel.active_tops),white);
                reading(0,2,tel.hwinfo_sources&1?L"NPU*":L"NPU",tel.npu_watts<0?"--":number("%.2f W",tel.npu_watts),green);
                reading(1,2,tel.hwinfo_sources&2?L"SoC*":L"SoC",tel.soc_watts<0?"--":number("%.1f W",tel.soc_watts),green);
                reading(0,3,L"Efficiency",tel.npu_watts>=.05 && tel.sustained_tops>.05 ?
                    number("%.2f TOPS/W",tel.sustained_tops/tel.npu_watts) : "--",green);
                std::string supply=tel.ac<0?"Power":tel.ac?"AC":"Battery";
                if(tel.battery>=0) supply+=" "+std::to_string(tel.battery)+"%";
                if(tel.thermal_state==1) supply+="  Warm";
                else if(tel.thermal_state>=2) supply += tel.thermal_stride_active ? "  Hot 1/2" : (tel.thermal_sync_mode ? "  Hot Int" : "  Hot 45Hz");
                reading(1,3,L"Power",supply,tel.thermal_state>=2?RGB(255,190,118):green);
                reading(0,4,L"Source",std::to_string(tel.width)+" x "+std::to_string(tel.height),white);
                std::string route=tel.is_dxgi?"DXGI":"WGC";
                if(!tel.arch_badge.empty()) route+="  "+tel.arch_badge;
                else if(tel.zero_copy_ion) route+="   ION";
                reading(1,4,L"Capture",route,white);
            }
            if(page_==BtnKind::Capture) {
                const char* timing[]={"System uses the Windows update interval.",
                    "Async requests 1 ms. Sync uses system timing.",
                    "Both Sync and Async request 1 ms.",
                    "Adaptive limits high rates on battery.",
                    "Eco limits high rates on AC and battery."};
                int mode=std::clamp(tel.wgc_policy,0,4);
                if(hover_idx_>=0 && hover_idx_<int(buttons_.size()) &&
                   buttons_[hover_idx_].kind==BtnKind::WindowInterval) mode=buttons_[hover_idx_].param;
                const int y=info_top_;
                text({13,y,383,y+20},to_wide(timing[mode]),font_body_,accent);
                fill_round(dc,{12,y+27,384,y+100},6,RGB(12,16,22),RGB(44,54,72));
                const char* modes[]={"Auto","WGC","DXGI"};
                text({20,y+32,376,y+52},to_wide(std::string("Requested ")+modes[std::clamp(tel.capture_mode,0,2)]+
                     "    "+tel.capture_target),font_body_,muted);
                text({20,y+52,376,y+72},to_wide(tel.capture_detail),font_body_,RGB(219,232,247));
                std::string actual=hooks_.active_output?hooks_.active_output():"No capture errors";
                if (is_on && tel.fresh_hz>0) actual+="     "+std::to_string(int(tel.fresh_hz+.5))+" fresh/s";
                text({20,y+72,376,y+92},to_wide(tel.capture_error.empty()?actual:"Last error   "+tel.capture_error),
                    font_small_,tel.capture_error.empty()?accent:RGB(255,190,118));
            }
        }
        const int deadline = hooks_.get_deadline ? hooks_.get_deadline() : 0;
        const bool local_motion = hooks_.get_local_motion && hooks_.get_local_motion();
        const bool direct_drive = hooks_.get_direct_drive && hooks_.get_direct_drive();
        if (!compact_ && page_==BtnKind::Tools && hooks_.get_deadline && hooks_.set_deadline) {
            using State = overlay_extras::DeadlineState;
            const wchar_t* status = L"BURST";
            COLORREF color = RGB(160, 185, 208);
            if (!deadline) status = L"Off";
            else if (!is_on || tel.family_switching) status = L"Paused";
            else if (tiled) status = L"Tiled";
            else if (!is_sync) status = L"Async";
            else if (tel.deadline_state == State::Idle) status = L"Idle";
            else if (tel.deadline_state == State::Unavailable) status = L"N/A";
            else if (tel.deadline_state == State::Duty) {
                status = L"Duty"; color = RGB(104, 232, 162);
            } else if (tel.deadline_state == State::Fallback) {
                status = L"Fallback"; color = RGB(255, 190, 68);
            }
            SetTextColor(dc, color);
            SelectObject(dc, font_small_);
            DrawTextW(dc, status, -1, &rc_deadline_status_, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }

        // Buttons
        for (int i = 0; i < int(buttons_.size()); ++i) {
            const auto& b = buttons_[size_t(i)];
            if (b.kind==BtnKind::Raise && !parked_) continue;
            const bool hov = (i == hover_idx_);
            const bool motion_button = b.kind == BtnKind::ToggleLocalMotion;
            const bool dd_button = b.kind == BtnKind::ToggleDirectDrive;
            const bool focus_check=b.kind==BtnKind::Foveation;
            const bool history_check=b.kind==BtnKind::InputHistory && b.param==history_toggle && !hooks_.history_lab;
            const bool stall_button=b.kind==BtnKind::StallRefresh;
            const bool checkbox = stall_button || b.kind==BtnKind::ShareCpu || history_check || focus_check || motion_button || dd_button || b.kind == BtnKind::ToggleSync || b.kind == BtnKind::ToggleDeadline;
            const bool checked = stall_button ? hooks_.get_stall() : b.kind==BtnKind::ShareCpu ? hooks_.get_share_cpu() : history_check ? history_on : b.kind==BtnKind::Foveation ? focus.enabled :
                motion_button ? local_motion : dd_button ? direct_drive : b.kind == BtnKind::ToggleSync ? is_sync : deadline > 0;
            COLORREF bg = hov ? RGB(44, 56, 76) : RGB(30, 38, 52);
            COLORREF bd = hov ? RGB(105, 130, 170) : RGB(56, 68, 90);
            COLORREF fg = RGB(225, 234, 248);
            std::string label = b.text;
            if (b.kind==BtnKind::Output) {
                label+="   ";
                label+=hexen::output_name(hooks_.output());
                if (hooks_.output()==hexen::Output::Auto) fg=RGB(135,224,247);
                if(hooks_.can_auto_output && !hooks_.can_auto_output()) {label="Compatible only"; fg=muted;}
            }
            if(b.kind==BtnKind::RefineTiles) {
                const bool on=hooks_.refine_tiles();
                label=on?"Tiles  On":"Tiles  Off";
                if(on) fg=RGB(135,224,247);
            }
            if (b.kind==BtnKind::FrameGen) {
                const bool on=hooks_.sync_frame_gen();
                label+=on ? (capture_tiles_layout_?"   On":"   On   /   experimental") : "   Off";
                if(on) fg=RGB(135,224,247);
                if(hooks_.can_frame_gen && !hooks_.can_frame_gen()) {label="Frame gen unavailable"; fg=muted;}
            }
            if (b.kind==BtnKind::EffectRate || b.kind==BtnKind::Prediction) {
                const auto rate=hooks_.effect_rate();
                const bool paused=!local_motion || is_sync || is_auto || tiled || focused;
                if(b.kind==BtnKind::EffectRate) {
                    label+="  ";
                    if(capture_tiles_layout_) label="Rate  ";
                    label+=hexen::update_label(rate);
                    if(paused && rate!=hexen::Rate::Full) {label=std::string(hexen::update_label(rate))+" paused"; fg=muted;}
                    else if(rate!=hexen::Rate::Full) fg=RGB(135,224,247);
                } else if(!hooks_.predict_effect()) label+="  Off";
                else if(paused) {label+="  paused";fg=muted;}
                else {label+="  On";fg=RGB(135,224,247);}
            }

            if(b.kind==BtnKind::InputHistory) {
                if(b.param==history_map) {
                    if(history_map_visible_) label="Performance";
                } else if(!history_available) {
                    fg=muted;
                } else if(hooks_.history_lab) {
                    if(b.param==history_toggle) label=history.first?"History T"+std::to_string(history.first):"History OFF";
                    if(b.param==history_cycle) label="Input "+std::to_string(history.second)+"%";
                    if(history.first && b.param==history_toggle) {fg=RGB(255,214,143);bd=RGB(202,149,66);}
                } else if(b.param==history.second) {
                    bg=history_on ? RGB(22,66,84) : RGB(40,55,72);
                    bd=history_on ? RGB(70,189,222) : RGB(121,159,188);
                    fg=history_on ? RGB(172,243,255) : RGB(210,224,240);
                }
            }
            if (b.kind==BtnKind::FoldStrip) {
                const bool up=!(folded_&b.param);
                if(up && b.param==1) label+=(lens_.scale > 2.0f) ? " 2.5x" : " 1.5x";
                keycap(dc,b.rc,up?RGB(17,27,41):RGB(57,67,87),RGB(130,147,168),up);
                const int x=b.rc.left+5;
                auto led=up?(b.param==1?RGB(99,241,255):RGB(163,246,102)):RGB(118,126,143);
                bar({x,13,x+4,21},led);
                bar({x,13,x+4,14},RGB(227,247,255));
                RECT rc=b.rc; rc.left+=9;
                text(rc,to_wide(label),font_small_,hov?RGB(255,255,255):up?led:fg,DT_CENTER);
                continue;
            }
            if (!compact_ && tab(b.kind)) {
                const bool current=page_==b.kind;
                bar(b.rc,current?RGB(27,52,69):hov?RGB(35,47,64):RGB(18,24,37));
                if(current) bar({b.rc.left,b.rc.bottom-2,b.rc.right,b.rc.bottom},accent);
                RECT rc=b.rc;
                rc.bottom-=3;
                text(rc,to_wide(label),current?font_bold_:font_body_,current?accent:hov?RGB(242,247,255):muted,DT_CENTER);
                const int surf_lock_v = hooks_.get_surface_lock ? hooks_.get_surface_lock() : 1;
                const auto wp_v = hooks_.get_white_point ? hooks_.get_white_point() : std::pair<int,int>{0, 100};
                const bool marked=(b.kind==BtnKind::Fovea && focus.enabled) ||
                    (b.kind==BtnKind::Image && ((hooks_.get_image && hooks_.get_image().active()) || wp_v.first != 0 || surf_lock_v != 1)) ||
                    (b.kind==BtnKind::Capture && tel.capture_denied);
                if (marked && !current)
                    bar({rc.right-6,rc.top+4,rc.right-2,rc.top+8},b.kind==BtnKind::Capture?RGB(253,159,98):accent);
                continue;
            }
            if (b.kind==BtnKind::Slider) {
                if(b.param==5) label="Width";
                if(b.param==6) label="Height";
                const auto t=hooks_.get_image ? hooks_.get_image() : overlay_extras::ImageTuning{};
                const auto wp_s=hooks_.get_white_point ? hooks_.get_white_point() : std::pair<int,int>{0, 100};
                const int wp_disp = (wp_s.first == 1) ? std::clamp(tel.effective_white_point_pct, 75, 135)
                                                      : std::clamp(wp_s.second, 75, 135);
                const int tone_disp = hooks_.get_nr_tone ? hexen::look::clamp_tone_pct(hooks_.get_nr_tone()) : 100;
                const int struct_disp = hooks_.get_nr_structure ? hexen::look::clamp_structure_pct(hooks_.get_nr_structure()) : 100;
                const int values[]={str_pct,t.lighting,t.color,t.detail,t.highlights,focus.width,focus.height,focus.x,focus.y,wp_disp,tone_disp,struct_disp};
                const int v=values[b.param], maxval=slider_max(b.param,focus), minval=slider_min(b.param,maxval);
                const int left=track_left(b), right=b.rc.right-48, cy=(b.rc.top+b.rc.bottom)/2;
                const int x=left+MulDiv(v-minval,right-left,maxval-minval);
                const bool active=hov || drag_==i;
                fill_round(dc,b.rc,5,active?RGB(32,48,65):RGB(22,31,44),RGB(53,69,89));
                fill_round(dc,{left,cy-2,right,cy+2},2,RGB(68,83,101),RGB(68,83,101));
                if (x>left) fill_round(dc,{left,cy-2,x,cy+2},2,RGB(94,184,242),RGB(94,184,242));
                if (maxval==150 || b.param==9 || b.param==10 || b.param==11) {
                    int tick=left+MulDiv(100-minval,right-left,maxval-minval);
                    fill_round(dc,{tick-1,cy-5,tick+1,cy+5},1,RGB(135,210,184),RGB(135,210,184));
                }
                keycap(dc,{x-6,cy-8,x+7,cy+8},RGB(112,140,170),RGB(220,242,255));
                for(int z=-2;z<=2;z+=2) bar({x+z,cy-4,x+z+1,cy+4},RGB(35,54,75));
                SelectObject(dc,compact_?font_small_:font_body_);
                SetTextColor(dc,RGB(226,236,248));
                RECT name{b.rc.left+7,b.rc.top,left-5,b.rc.bottom};
                DrawTextW(dc,to_wide(label).c_str(),-1,&name,DT_LEFT|DT_VCENTER|DT_SINGLELINE);
                RECT value{right+5,b.rc.top,b.rc.right-5,b.rc.bottom};
                SetTextColor(dc,RGB(148,215,255));
                DrawTextW(dc,(std::to_wstring(v)+L"%").c_str(),-1,&value,DT_RIGHT|DT_VCENTER|DT_SINGLELINE);
                continue;
            }
            if(b.kind==BtnKind::Raise || b.kind==BtnKind::DockLens || b.kind==BtnKind::HideLens) {
                keycap(dc,b.rc,hov?RGB(51,84,107):RGB(28,47,69),RGB(79,117,145));
                text(b.rc,to_wide(label),font_small_,hov?RGB(255,255,255):accent,DT_CENTER);
                continue;
            }
            if (b.kind==BtnKind::WindowInterval) {
                if (b.param==tel.wgc_policy) {
                    bg=RGB(22,66,84); bd=RGB(70,189,222); fg=RGB(172,243,255);
                }
            } else if (b.kind==BtnKind::PreviewInput || b.kind==BtnKind::Outline) {
                const bool preview=b.kind==BtnKind::PreviewInput;
                if (!b.param) {
                    RECT rc{12,b.rc.top,b.rc.left-3,b.rc.bottom};
                    SelectObject(dc,font_body_);
                    SetTextColor(dc,RGB(166,190,211));
                    DrawTextW(dc,preview ? L"Preview" : L"Outline",-1,&rc,DT_LEFT|DT_VCENTER|DT_SINGLELINE);
                }
                const bool enabled=view_available(cur_p,focus,b);
                if (!enabled) fg=RGB(118,132,150);
                else if ((preview ? focus.preview : focus.outline)==b.param) {
                    const bool amber=b.param==2;
                    bg=amber ? RGB(85,56,22) : RGB(22,66,84);
                    bd=amber ? RGB(255,181,68) : RGB(70,189,222);
                    fg=amber ? RGB(255,215,167) : RGB(172,243,255);
                }
            } else if (b.kind==BtnKind::ResetFocus) {
                label="Reset";
            } else if (b.kind==BtnKind::SingleMode) {
                if (!b.param) {
                    RECT rc{12,b.rc.top,b.rc.left-4,b.rc.bottom};
                    SelectObject(dc,font_body_);
                    SetTextColor(dc,RGB(166,190,211));
                    DrawTextW(dc,L"1x  Grid",-1,&rc,DT_LEFT|DT_VCENTER|DT_SINGLELINE);
                }
                label=label.substr(3);
                if (int(focus.single)==b.param) {
                    bg=RGB(22,66,84); bd=RGB(70,189,222); fg=RGB(172,243,255);
                }
            } else if (b.kind==BtnKind::PairMode) {
                if (b.param==1 || b.param==4) {
                    RECT rc{12,b.rc.top,b.rc.left-4,b.rc.bottom};
                    SelectObject(dc,font_body_);
                    SetTextColor(dc,RGB(166,190,211));
                    DrawTextW(dc,b.param==1 ? L"2x  First pass" : L"2x  Both",-1,&rc,DT_LEFT|DT_VCENTER|DT_SINGLELINE);
                }
                if (int(focus.pair)==b.param) {
                    bg=RGB(22,66,84); bd=RGB(70,189,222); fg=RGB(172,243,255);
                }
                if (!pair_available(cur_p,focus,b.param)) fg=RGB(118,132,150);
            } else if (b.kind==BtnKind::Capture && compact_) {
                label=hooks_.get_history && !hooks_.history_lab ?
                    (tel.capture_denied ? "Capture issue" :
                     tel.is_dxgi ? (tel.hdr_active ? "DXGI HDR" : "DXGI capture")
                                 : (tel.hdr_active ? "WGC HDR"  : "WGC capture")) :
                    tel.toast_text.empty()?tel.capture_status:tel.toast_text;
            } else if (b.kind==BtnKind::CurrentPreset) {
                label=compact_ ? (cur_f>=0 && cur_f<int(families_.size()) ?
                    families_[cur_f].short_label+"   " : "")+active_short : active_lbl;
                bg=hov?RGB(34,53,74):RGB(22,33,46);
                fg=active_is_2x?RGB(255,205,124):accent;
            } else if (b.kind==BtnKind::RestoreImage && !have_stored_image_) {
                fg=RGB(130,146,170);
            } else if (b.kind==BtnKind::CaptureAction && b.param>=int(HexEnTray::AutoCapture) &&
                       b.param-int(HexEnTray::AutoCapture)==tel.capture_mode) {
                bg=RGB(22,66,84); bd=RGB(70,189,222);
            } else if (b.kind == BtnKind::Close) {
                bg = hov ? RGB(165, 48, 58) : RGB(40, 48, 64);
                bd = hov ? RGB(220, 90, 100) : RGB(68, 78, 98);
            } else if (b.kind == BtnKind::ToggleMini) {
                bg = hov ? RGB(52, 76, 108) : RGB(40, 48, 64);
                bd = hov ? RGB(112, 186, 240) : RGB(68, 78, 98);
            } else if (b.kind==BtnKind::Models) {
                label=cur_f>=0 && cur_f<int(families_.size()) ? families_[cur_f].short_label : "Models";
                label+=page_==BtnKind::Models?"   ^":"   \xe2\x96\xbe";
                if(page_==BtnKind::Models) { fg=accent; bd=RGB(70,189,222); }
            } else if (b.kind==BtnKind::ModelPage) {
                if ((b.param<0 && !model_page_) || (b.param>0 &&
                    (model_page_+1)*models_per_page>=int(families_.size()))) fg=RGB(118,132,150);
            } else if (b.kind == BtnKind::Family) {
                const bool sel = (b.param == cur_f);
                if (sel) {
                    bg = RGB(22,66,84);
                    bd = RGB(70,189,222);
                    fg = RGB(255, 255, 255);
                }
            } else if (b.kind == BtnKind::Preset) {
                const bool sel = (b.param == cur_p);
                const bool is2 = (b.param >= 0 && b.param < int(presets_.size()) && presets_[size_t(b.param)].is_2x);
                if (sel) {
                    bg = is2 ? RGB(79,57,27) : RGB(22,66,84);
                    bd = is2 ? RGB(236,177,89) : RGB(70,189,222);
                    fg = RGB(255, 255, 255);
                }
            } else if (b.kind == BtnKind::ToggleEnabled) {
                label = is_on ? "Effect: ON" : "Effect: OFF";
                bg = is_on ? RGB(22, 92, 54) : RGB(112, 34, 42);
                bd = is_on ? RGB(72, 210, 130) : RGB(225, 92, 102);
            } else if (checkbox) {
                bg = checked ? RGB(22,55,71) : (hov ? RGB(44, 56, 76) : RGB(30, 38, 52));
                bd = checked ? RGB(63,140,168) : (hov ? RGB(105, 130, 170) : RGB(68, 82, 106));
                fg = checked ? RGB(255, 255, 255) : RGB(215, 226, 244);
            } else if (b.kind == BtnKind::DeadlineRate) {
                label = std::to_string(deadline ? deadline : last_deadline_hz_) + " Hz";
            } else if (b.kind == BtnKind::ToggleNative) {
                label = is_nat ? "RGB-JBU" : "Bilinear";
                label = "Filter   " + label;
            } else if (b.kind == BtnKind::CycleBoost) {
                char bb[32];
                std::snprintf(bb, sizeof(bb), "Boost %.2fx", bst);
                label = bb;
            } else if (b.kind == BtnKind::CycleSplit) {
                static constexpr const char* kSplitLbl[6] = {
                    "Split: OFF", "Split: 50%", "Split: 25%", "Split: 75%", "Split: Cursor", "Split: Loupe"
                };
                const int sm = std::clamp(split_m, 0, 5);
                label = kSplitLbl[sm];
                if (sm > 0) {
                    bg = (sm >= 4) ? RGB(24, 96, 118) : RGB(22, 84, 108);
                    bd = (sm >= 4) ? RGB(110, 236, 255) : RGB(82, 218, 255);
                    fg = RGB(255, 255, 255);
                }
            } else if (b.kind == BtnKind::ToggleAuto) {
                label = is_auto ? (hooks_.calibrated && hooks_.calibrated() ? "Auto: CAL" : "Auto: ON") : "Auto: OFF";
                if (is_auto) {
                    bg = RGB(24, 92, 64);
                    bd = RGB(84, 224, 154);
                    fg = RGB(255, 255, 255);
                }
            } else if (b.kind == BtnKind::ToggleHudGuard) {
                label = is_hud ? "HUD: ON" : "HUD: OFF";
                if (is_hud) {
                    bg = RGB(30, 82, 118);
                    bd = RGB(102, 206, 255);
                    fg = RGB(255, 255, 255);
                }
            } else if (b.kind == BtnKind::CycleHdr) {
                const int hm = hooks_.get_hdr_mode ? std::clamp(hooks_.get_hdr_mode(), 0, 2) : 0;
                if(hooks_.can_hdr && !hooks_.can_hdr()) {label="HDR unavailable"; fg=muted;}
                else if (hm == 1) {
                    label = "HDR: ON";
                    bg = RGB(84, 58, 20);
                    bd = RGB(248, 196, 86);
                    fg = RGB(255, 255, 255);
                } else if (hm == 2) {
                    label = "HDR: OFF";
                } else {
                    label = tel.hdr_active ? "HDR: Auto*" : "HDR: Auto";
                    if (tel.hdr_active) {
                        bg = RGB(24, 86, 76);
                        bd = RGB(104, 232, 196);
                        fg = RGB(255, 255, 255);
                    }
                }
            } else if (b.kind == BtnKind::CycleWhitePoint) {
                const auto wp_cur = hooks_.get_white_point ? hooks_.get_white_point() : std::pair<int,int>{0, 100};
                if (wp_cur.first == 1) {
                    const int milli = (tel.effective_white_point_milli >= 700 && tel.effective_white_point_milli <= 1500)
                                          ? tel.effective_white_point_milli
                                          : tel.effective_white_point_pct * 10;
                    label = "WP: Auto (" + std::to_string(milli / 10) + "." + std::to_string(milli % 10) + "%)";
                    bg = RGB(24, 84, 74);
                    bd = RGB(96, 224, 186);
                    fg = RGB(255, 255, 255);
                } else if (wp_cur.first == 2) {
                    label = "WP: " + std::to_string(wp_cur.second) + "%";
                    bg = RGB(74, 58, 24);
                    bd = RGB(236, 184, 84);
                    fg = RGB(255, 255, 255);
                } else {
                    label = "WP: Off";
                }
            } else if (b.kind == BtnKind::CycleSurfaceLock) {
                const int sl = hooks_.get_surface_lock ? std::clamp(hooks_.get_surface_lock(), 0, 2) : 1;
                static constexpr const char* kLockLbl[3] = {"Lock: Off", "Lock: Balanced", "Lock: Strict"};
                label = kLockLbl[sl];
                if (sl == 1) {
                    bg = RGB(22, 66, 84);
                    bd = RGB(70, 189, 222);
                    fg = RGB(240, 250, 255);
                } else if (sl == 2) {
                    bg = RGB(26, 86, 98);
                    bd = RGB(110, 232, 255);
                    fg = RGB(255, 255, 255);
                }
            } else if (b.kind == BtnKind::CycleXray) {
                static constexpr const char* kXrayLbl[3] = {"X-Ray: OFF", "X-Ray: Dlt", "X-Ray: Heat"};
                const int xm = std::clamp(xray_m, 0, 2);
                label = kXrayLbl[xm];
                if (xm > 0) {
                    bg = (xm == 1) ? RGB(92, 54, 120) : RGB(126, 72, 22);
                    bd = (xm == 1) ? RGB(196, 138, 255) : RGB(255, 186, 78);
                    fg = RGB(255, 255, 255);
                }
            } else if (b.kind == BtnKind::SnapPng) {
                label = "Snap PNG";
                bg = hov ? RGB(44, 88, 106) : RGB(30, 50, 66);
                bd = hov ? RGB(106, 220, 255) : RGB(68, 114, 144);
            } else if (b.kind == BtnKind::PinApp) {
                if (tel.current_app_exe.empty()) {
                    label = "Focus a game to pin its settings";
                    fg = RGB(150, 162, 184);
                } else if (tel.current_app_pinned) {
                    label = "Unpin settings for " + tel.current_app_exe;
                    bg = RGB(22, 82, 64);
                    bd = RGB(88, 220, 162);
                    fg = RGB(240, 255, 248);
                } else {
                    label = "Pin settings for " + tel.current_app_exe;
                    bg = hov ? RGB(44, 62, 88) : RGB(28, 38, 54);
                    bd = hov ? RGB(114, 158, 212) : RGB(62, 78, 104);
                }
            }

            const bool display=b.kind==BtnKind::CurrentPreset || (b.kind==BtnKind::Capture && compact_);
            if(display) { bg=RGB(4,14,19); fg=active_is_2x?RGB(255,198,92):RGB(164,250,114); }
            keycap(dc,b.rc,bg,bd,display);
            if(display && !compact_) {
                for(int q=0;q<5;++q) {
                    int x=b.rc.left+10+q*4;
                    int h=is_on ? 3+std::clamp(int(tel.fresh_hz/6)-2*std::abs(q-2),0,10) : 2;
                    for(int z=0;z<h;z+=3)
                        bar({x,b.rc.bottom-7-z,x+3,b.rc.bottom-5-z},is_on?fg:muted);
                }
            }
            if (b.kind==BtnKind::Family) {
                const bool selected=b.param==cur_f;
                text({b.rc.left+12,b.rc.top,b.rc.right-86,b.rc.bottom},to_wide(label),
                    selected?font_bold_:font_body_,fg);
                text({b.rc.right-85,b.rc.top,b.rc.right-12,b.rc.bottom},
                    selected?L"Active":L"Switch",font_body_,selected?accent:muted,DT_RIGHT);
                continue;
            }
            if (checkbox) {
                const int cy = (b.rc.top + b.rc.bottom) / 2;
                const RECT cb{b.rc.left + 11, cy - 7, b.rc.left + 25, cy + 7};
                fill_round(dc, cb, 3,
                           checked ? RGB(38, 142, 168) : RGB(14, 18, 26),
                           checked ? RGB(154, 228, 255) : RGB(118, 136, 164));
                if (checked) {
                    HPEN cpen = CreatePen(PS_SOLID, 2, RGB(255, 255, 255));
                    HGDIOBJ ocp = SelectObject(dc, cpen);
                    MoveToEx(dc, cb.left + 3, cb.top + 7, nullptr);
                    LineTo(dc, cb.left + 6, cb.top + 10);
                    LineTo(dc, cb.left + 11, cb.top + 4);
                    SelectObject(dc, ocp);
                    DeleteObject(cpen);
                }
                SelectObject(dc, checked ? font_bold_ : font_body_);
                SetTextColor(dc, fg);
                RECT rcb{cb.right + 6, b.rc.top, b.rc.right - 4, b.rc.bottom};
                const wchar_t* caption = b.kind == BtnKind::ToggleSync ? L"Sync" : L"NPU deadline";
                if (b.kind == BtnKind::ShareCpu)
                    caption = tel.effective_share_cpu && !checked ? L"Share CPU (Auto)" : L"Share CPU";
                if (stall_button && hooks_.output && hooks_.toggle_output) {
                    const bool paused=is_sync || tiled || tel.is_dxgi || tel.capture_mode==2 || (hooks_.gpu_active && hooks_.gpu_active());
                    caption=checked && paused ? L"Refresh paused" : L"Stall-aware refresh";
                    if (checked && paused) SetTextColor(dc,RGB(255,199,125));
                } else if (stall_button) {
                    caption=L"Stall-aware refresh";
                    const bool paused=is_sync || tiled || tel.is_dxgi || tel.capture_mode==2;
                    text({b.rc.right-152,b.rc.top,b.rc.right-10,b.rc.bottom},
                         checked && paused ? L"Paused" : L"Async  /  WGC",font_small_,
                         checked && paused ? RGB(255,199,125) : muted,DT_RIGHT);
                    SelectObject(dc,checked ? font_bold_ : font_body_);
                    SetTextColor(dc,fg);
                }
                if (focus_check) caption=L"Foveated NR";
                std::wstring history_label;
                if(history_check) {
                    history_label=compact_ ? L"History" : L"Neural history";
                    if(!history_available) { history_label+=L" (paused)"; SetTextColor(dc,muted); }
                    else if(compact_) history_label+=L"   "+std::to_wstring(history.second)+L"%";
                    caption=history_label.c_str();
                }
                if (motion_button) {
                    caption=compact_ ? (tiled || is_sync ? L"Motion (paused)" : L"Local motion") :
                        L"Local motion compensation";
                    if(!compact_ && (tiled || is_sync)) {
                        text({b.rc.right-111,b.rc.top,b.rc.right-10,b.rc.bottom},
                             tiled ? L"Paused for stills" : L"Async only",font_small_,RGB(255,199,125),DT_RIGHT);
                        SelectObject(dc,checked ? font_bold_ : font_body_);
                        SetTextColor(dc,fg);
                    }
                }
                DrawTextW(dc, caption, -1, &rcb, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                continue;
            }
            const bool bold_sel = (b.kind == BtnKind::Preset && b.param == cur_p) ||
                                  (b.kind == BtnKind::Family && b.param == cur_f);
            const bool compact_btn = (b.kind==BtnKind::Output || b.kind==BtnKind::RefineTiles || b.kind==BtnKind::Prediction || b.kind==BtnKind::EffectRate || b.kind==BtnKind::WindowInterval || b.kind == BtnKind::ToggleAuto || b.kind == BtnKind::ToggleHudGuard ||
                                      b.kind == BtnKind::CycleHdr || b.kind == BtnKind::CycleWhitePoint || b.kind == BtnKind::CycleSurfaceLock ||
                                      b.kind == BtnKind::CycleXray || b.kind == BtnKind::SnapPng ||
                                      b.kind == BtnKind::InputHistory || b.kind == BtnKind::PinApp);
            SelectObject(dc, display?font_display_:bold_sel ? font_bold_ : (compact_btn ? font_small_ : font_body_));
            SetTextColor(dc, fg);
            std::wstring wl = to_wide(label);
            RECT rtxt = b.rc;
            if (display && !compact_) {
                rtxt.left+=30; rtxt.right-=8;
                SIZE width{};
                GetTextExtentPoint32W(dc,wl.c_str(),int(wl.size()),&width);
                if (width.cx>rtxt.right-rtxt.left) SelectObject(dc,font_body_);
            }
            if (!b.sub.empty()) {
                rtxt.left += 8;
                DrawTextW(dc, wl.c_str(), -1, &rtxt, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                SelectObject(dc, font_small_);
                SetTextColor(dc, (b.param == cur_p) ? RGB(230, 238, 250) : RGB(138, 152, 174));
                RECT rsub = b.rc;
                rsub.right -= 7;
                std::wstring wsub = to_wide(b.sub);
                DrawTextW(dc, wsub.c_str(), -1, &rsub, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
            } else {
                rtxt.left += 3;
                rtxt.right -= 3;
                DrawTextW(dc, wl.c_str(), -1, &rtxt, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            }
        }

        // Footer hint
        SelectObject(dc, font_small_);
        SetTextColor(dc, RGB(159, 179, 202));
        RECT rf{8, y_footer_, panel_w_ - 8, panel_h_ - 4};
        const auto hint=page_==BtnKind::Fovea ? pair_hint(cur_p,focus) : std::wstring{};
        std::wstring footer=compact_ && !tel.toast_text.empty() ? to_wide(tel.toast_text) :
            compact_ ? to_wide(active_short+"    "+std::to_string(int(tel.fps+.5))+" FPS    "+(is_sync?"Sync":"Async"))
            : page_==BtnKind::Fovea ? (
                tiled ? L"Paused   /   tiled still preset" :
                !hint.empty() ? hint :
                !focus.enabled ? L"Enable Foveated NR to use these settings" :
                !is_sync && !active_is_2x && !async_1x_allowed() ? L"Async   /   choose a 2x preset and a First pass mode" :
                !is_sync && active_is_2x && !foveated::first_only(focus.pair) ? L"Uniform   /   Async supports the First pass row" :
                active_is_2x && focus.pair==foveated::Pair::Off ? L"2x uniform   /   select a mode in either row" :
                active_is_2x && focus.pair==foveated::Pair::Dense && (focus.width>65 || focus.height>65) ?
                    L"Dense paused   /   reduce both axes to 65% or less" :
                !is_on && !lens_.shown() ? L"Enable Effect or Lens to check the working grid" :
                !focused && !active_is_2x && focus.single==foveated::Single::Super640 ?
                    (async_1x_allowed() ? L"Uniform   /   choose 1x 640 for 800x450 effective center"
                                        : L"Uniform   /   choose 1x 640 in Sync for 800x450 effective center") :
                !focused && !active_is_2x && focus.single!=foveated::Single::Step ?
                    L"Uniform   /   choose 448 or 512 with the target installed" :
                !focused ? L"Uniform   /   no compatible smaller grid for this mode" :
                active_is_2x ? to_wide((focus.preview==2 ? "Input 2    " : focus.preview ? "Input 1    " : is_sync ? "Grids  " : local_motion ? "Async + motion   " : "Async   ")+tel.pair_grids+"     Center  "+tel.pair_center) :
                focus.preview ? L"Packed input preview   /   snapshots stay clean" :
                !tel.protected_center.empty() ? to_wide("Protected center   "+tel.protected_center+"    /    adaptive edges") :
                L"Center protected   /   edges use fewer samples")
            : page_==BtnKind::Image ? L"Store A keeps the four tuning values in memory"
            : page_==BtnKind::Tools ? L"Local motion uses Async. NPU deadline uses Sync."
            : page_==BtnKind::Models ? L"Select a model to return to Presets"
            : page_==BtnKind::Capture ? (tel.shortcut_failures ? L"Shortcut unavailable. Use the tray menu." :
                L"Try borderless windowed mode if the effect is missing")
            : to_wide(tel.capture_status.empty() ? "Insert   Menu      Ctrl+Alt+N   Mini      Ctrl+Alt+F12   Exit" : tel.capture_status);
        if(hover_idx_>=0 && hover_idx_<int(buttons_.size())) {
            const auto& b=buttons_[hover_idx_];
            switch (b.kind) {
                case BtnKind::FoldStrip:
                    footer=b.param==1 ? L"Lens cycles 1.5x, 2.5x and off. Right-click glass to hide." :
                                        L"Show or hide the scrolling display";
                    break;
                case BtnKind::InputHistory:
                    footer=b.param==history_map ? (history_map_visible_ ? L"Return to live performance" : L"Show accepted and rejected history") :
                        !history_available ? L"Available with real-time neural presets" :
                        hooks_.history_lab ? L"Lab   /   T0 off   /   T1 same   /   T2 global   /   T3-6 local" :
                        compact_ ? L"T4   /   Change the mix in Tools" :
                        b.param>0 && !history_on ? L"Choose a mix, then check Neural history" :
                        b.param>0 ? L"History mix   /   Start at 25% to limit trails" :
                        L"T4   /   Reuse detail from the previous frame in Sync or Async";
                    break;
                case BtnKind::Capture:
                    if(compact_) footer=to_wide(tel.capture_status);
                    break;
                case BtnKind::HideLens: footer=L"Fold the lens and pause preview"; break;
                case BtnKind::Raise: footer=L"Bring the controls back above the taskbar"; break;
                case BtnKind::DockLens:
                    footer=L"Drag glass to float. Double-click it to dock.";
                    break;
                case BtnKind::Slider: footer=L"Drag to adjust. Right-click to reset this slider."; break;
                case BtnKind::ToggleSync: footer=is_sync ? L"Uncheck for Async and Local motion" :
                    L"Sync waits for the correction before display"; break;
                case BtnKind::ToggleAuto: footer=L"Auto chooses a preset. Picking one turns Auto off."; break;
                case BtnKind::CurrentPreset: footer=L"Open the preset list"; break;
                case BtnKind::ShareCpu: footer=L"Up to four display workers. Try Async in busy games."; break;
                case BtnKind::StallRefresh: footer=L"Refresh lighting during a slow capture. Uses more CPU."; break;
                case BtnKind::RefineTiles: footer=L"V81 refines difficult tiles when time permits."; break;
                case BtnKind::Prediction: footer=L"Experimental. Use two real keys at reduced rates."; break;
                case BtnKind::FrameGen: footer=hooks_.can_frame_gen && !hooks_.can_frame_gen() ?
                    L"Needs a waitable two-slot presentation queue." : L"Between finished Sync frames. Adds input lag."; break;
                case BtnKind::EffectRate: footer=L"Half+ alternates inference and warp. Refreshes on change."; break;
                case BtnKind::Output: footer=hooks_.can_auto_output && !hooks_.can_auto_output() ?
                    L"Auto requires X2, a recent Adreno driver and FP16." : L"Auto prefers opaque DXGI. Compatible uses CPU."; break;
                case BtnKind::ToggleLocalMotion: footer=L"Align the last correction in Async"; break;
                case BtnKind::ToggleDirectDrive: footer=L"Direct Drive inline GPU short-step motion (DX12 & Vulkan)"; break;
                case BtnKind::Tools: footer=L"Neural history, motion, timing and power"; break;
                case BtnKind::Models: footer=L"Switch the active model"; break;
                case BtnKind::ToggleDeadline: footer=L"Allow lower NPU power when Sync has time to spare"; break;
                case BtnKind::CycleSplit: footer=L"Cycle comparisons, cursor wipe and loupe"; break;
                case BtnKind::ToggleNative: footer=L"Switch between RGB-JBU and bilinear filtering"; break;
                case BtnKind::ToggleHudGuard: footer=L"Protect bright interface text from the neural edit"; break;
                case BtnKind::CycleHdr:
                    footer = to_wide("16-bit scRGB HDR (Ctrl+Alt+R): " +
                        std::string(tel.os_hdr_enabled ? "Win HDR ON" : "Win HDR OFF") +
                        "  /  " + std::to_string(tel.sdr_white_nits) + " nits");
                    break;
                case BtnKind::CycleWhitePoint: footer=L"Exposure anchor for DLSS 5: Off, Auto damped, or Manual"; break;
                case BtnKind::CycleSurfaceLock: footer=L"Anti-detachment edge and chroma lock in Async mode"; break;
                case BtnKind::Preset:
                    if(!presets_[b.param].label.empty()) footer=to_wide(presets_[b.param].label);
                    break;
                default: break;
            }
        }
        DrawTextW(dc, footer.c_str(), -1, &rf,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

        BitBlt(screen_dc, 0, 0, panel_w_, panel_h_, dc, 0, 0, SRCCOPY);
        SelectObject(dc, old_bmp);
        DeleteObject(bmp);
        DeleteDC(dc);
        last_paint_sig_ = build_paint_signature();
    }

    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
        auto* self = reinterpret_cast<OverlayControlPanel*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self) return DefWindowProcW(hwnd, msg, wp, lp);

        switch (msg) {
            case WM_DESTROY:
                self->bind_grab(false);
                self->visible_=false;
                return 0;
            case WM_HOTKEY:
                if(wp==kGrab) { self->grab_cursor(); return 0; }
                return DefWindowProcW(hwnd,msg,wp,lp);
            case WM_MOUSEACTIVATE:
                return MA_NOACTIVATE;
            case WM_SETCURSOR:
                if(LOWORD(lp)==HTCAPTION) { SetCursor(LoadCursorW(nullptr,IDC_SIZEALL)); return TRUE; }
                return DefWindowProcW(hwnd,msg,wp,lp);
            case WM_NCHITTEST: {
                POINT pt{short(LOWORD(lp)), short(HIWORD(lp))};
                ScreenToClient(hwnd, &pt);
                if (self->mini_mode_) {
                    return (self->hit_test(pt) < 0) ? HTCAPTION : HTCLIENT;
                }
                if (pt.y >= 0 && pt.y < (self->dashboard()?MulDiv(self->panel_h_,51,self->logical_h_):parked_h) && self->hit_test(pt) < 0) {
                    return HTCAPTION; // Drag anywhere in title bar
                }
                return HTCLIENT;
            }
            case WM_NCLBUTTONDBLCLK:
                if (wp == HTCAPTION && !self->hooks_.standalone) {
                    const bool nm = !self->mini_mode_;
                    self->set_mini_mode(nm);
                    if (self->hooks_.set_mini) self->hooks_.set_mini(nm);
                    return 0;
                }
                return DefWindowProcW(hwnd, msg, wp, lp);
            case WM_DPICHANGED:
                if(self->dashboard()) self->reflow();
                return 0;
            case WM_MOUSEMOVE: {
                POINT pt{short(LOWORD(lp)), short(HIWORD(lp))};
                if (self->drag_>=0) { self->update_drag(pt.x); return 0; }
                int h = self->hit_test(pt);
                if (h != self->hover_idx_) {
                    self->hover_idx_ = h;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                return 0;
            }
            case WM_MOUSELEAVE:
                if (self->hover_idx_ != -1) {
                    self->hover_idx_ = -1;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            case WM_RBUTTONDOWN:
                self->reset_slider(self->hit_test({short(LOWORD(lp)),short(HIWORD(lp))}));
                return 0;
            case WM_LBUTTONDOWN: {
                POINT pt{short(LOWORD(lp)), short(HIWORD(lp))};
                int idx = self->hit_test(pt);
                if (idx >= 0) self->handle_click(idx);
                self->update_drag(pt.x);
                return 0;
            }
            case WM_LBUTTONUP:
                self->update_drag(short(LOWORD(lp)));
                self->finish_drag();
                return 0;
            case WM_CAPTURECHANGED:
            case WM_CANCELMODE:
                self->finish_drag();
                return 0;
            case PanelStrip::dock_change:
                if(wp) self->lens_.set_docked(!self->lens_.docked);
                self->animate_next_lens_=true;
                self->reflow();
                return 0;
            case PanelStrip::fold:
                self->toggle_strip(int(wp));
                return 0;
            case WM_SETTINGCHANGE:
                if(wp==SPI_SETWORKAREA && self->hwnd_) self->reflow();
                return 0;
            case WM_DISPLAYCHANGE:
                if(self->hwnd_) self->reflow();
                return 0;
            case WM_MOVING:
                self->fit_panel(*reinterpret_cast<RECT*>(lp));
                return TRUE;
            case WM_MOVE: {
                RECT r{};
                if(self->hwnd_ && GetWindowRect(hwnd,&r)) {
                    const auto area=PanelStrip::panel_area(r);
                    self->update_edge(r,area);
                    self->lens_.headroom=self->lens_room(area);
                    self->place_emblem(r);
                }
                if(self->lens_.shown()) self->lens_.place(false);
                if(self->marquee_.shown()) self->marquee_.place();
                return 0;
            }
            case WM_EXITSIZEMOVE: {
                self->sync_strips();
                RECT wr{};
                if (GetWindowRect(hwnd, &wr) && self->hooks_.on_move) {
                    self->hooks_.on_move(int(wr.left), int(wr.top));
                }
                return 0;
            }
            case WM_TIMER:
                if (wp == kRefreshTimerId) {
                    self->refresh_timer_ticks_.fetch_add(1, std::memory_order_relaxed);
                    if (self->visible_) {
                        if (self->shows_power() && (self->visible_tick_div_++ % 4u) == 0u && self->hooks_.on_visible_tick) {
                            self->hooks_.on_visible_tick();
                        }
                        self->update_strips();
                        if (!self->dashboard() && !self->compact_ && !self->mini_mode_ && self->page_==BtnKind::Capture &&
                            ((self->hooks_.get_sync && self->capture_sync_layout_!=self->hooks_.get_sync()) ||
                             self->capture_tiles_layout_!=self->tiles_available()))
                            self->reflow();
                        if (self->build_paint_signature() != self->last_paint_sig_) {
                            InvalidateRect(hwnd, nullptr, FALSE);
                        }
                    }
                }
                return 0;
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT: {
                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(hwnd, &ps);
                self->paint(hdc);
                EndPaint(hwnd, &ps);
                return 0;
            }
            default:
                return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    HWND hwnd_ = nullptr;
    bool visible_ = false;
    bool mini_mode_ = false;
    bool stop_timer_when_hidden_ = true;
    bool timer_active_ = false;
    uint32_t visible_tick_div_ = 0;
    std::atomic<uint64_t> refresh_timer_ticks_{0};
    int panel_w_ = 356;
    int panel_h_ = 360;
    int y_footer_ = 330;
    int hover_idx_ = -1;
    std::vector<LadderPreset> presets_;
    std::vector<ModelFamilyTab> families_;
    std::vector<Button> buttons_;
    PanelHooks hooks_;
    int last_deadline_hz_ = overlay_extras::default_deadline_hz;
    RECT rc_deadline_status_{};
    HFONT font_display_=nullptr;
    HFONT font_title_ = nullptr;
    HFONT font_body_ = nullptr;
    HFONT font_bold_ = nullptr;
    HFONT font_small_ = nullptr;
    std::string last_paint_sig_;
};

}  // namespace unified_panel
