#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

namespace hexen::autolock {

struct Rect {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;

    int width() const { return right - left; }
    int height() const { return bottom - top; }
    bool valid() const { return width() > 0 && height() > 0; }
};

struct WindowCandidate {
    uint64_t id = 0;                 // opaque window handle (HWND)
    uint32_t pid = 0;
    bool visible = false;
    bool minimized = false;
    bool cloaked = false;
    bool is_shell = false;           // known OS shell window class
    bool is_tool_window = false;     // WS_EX_TOOLWINDOW
    bool has_caption = false;        // (style & WS_CAPTION) == WS_CAPTION
    bool is_system_exe = false;      // explorer.exe, shellexperiencehost.exe, etc.
    bool is_foreground = false;
    bool on_preferred_monitor = true;
    Rect window_rect{};
    Rect monitor_rect{};
    Rect work_rect{};
};

enum class Trigger {
    EffectEnable,    // user toggled enhancement ON (Ctrl+Alt+F8, panel, or tray)
    RendererSelect,  // user selected Auto, DX12, or Vulkan in Graphics backend
    LockButton,      // user clicked one-click "Lock game window" action
};

struct TriggerInput {
    Trigger trigger = Trigger::EffectEnable;
    bool monitor_mode = false;          // currently targeting Whole Display
    bool wgc_monitor_fallback = false;  // window WGC fell back to Monitor WGC crop
    bool active_is_dxgi = false;        // currently capturing via DXGI Desktop Duplication
    bool user_chose_monitor = false;    // user explicitly chose Whole Display or released via Ctrl+Alt+F6
    bool wants_gpu_output = false;      // requested backend is Auto, DX12, or Vulkan
    bool allow_auto_output = false;     // hardware/driver qualifies for GPU output
    bool explicit_cli_monitor = false;  // launched explicitly with --monitor N on CLI
};

inline bool is_system_shell_exe(const std::string& exe_lower) {
    if (exe_lower.empty()) return false;
    static constexpr const char* kShellExes[] = {
        "explorer.exe",
        "shellexperiencehost.exe",
        "startmenuexperiencehost.exe",
        "searchhost.exe",
        "searchapp.exe",
        "searchui.exe",
        "lockapp.exe",
        "screenclippinghost.exe",
        "textinputhost.exe",
        "dwm.exe",
        "taskmgr.exe",
    };
    for (const char* s : kShellExes) {
        if (exe_lower == s) return true;
    }
    return false;
}

inline bool is_borderless_fullscreen(const WindowCandidate& c) {
    if (c.id == 0 || !c.visible || c.minimized || c.cloaked) return false;
    if (c.is_shell || c.is_tool_window || c.is_system_exe) return false;
    if (!c.window_rect.valid() || !c.monitor_rect.valid()) return false;

    const int mw = c.monitor_rect.width();
    const int mh = c.monitor_rect.height();
    if (mw < 320 || mh < 240) return false;

    // Must cover all 4 edges of the full monitor rect (including taskbar area) within 4 px,
    // without spanning wildly beyond a single monitor (allows up to 48 px for invisible DWM frame).
    constexpr int kEdgeTol = 4;
    constexpr int kMaxOverscan = 48;
    const bool covers_monitor =
        c.window_rect.left <= c.monitor_rect.left + kEdgeTol &&
        c.window_rect.top <= c.monitor_rect.top + kEdgeTol &&
        c.window_rect.right >= c.monitor_rect.right - kEdgeTol &&
        c.window_rect.bottom >= c.monitor_rect.bottom - kEdgeTol;
    if (!covers_monitor) return false;
    if (c.window_rect.width() > mw + kMaxOverscan || c.window_rect.height() > mh + kMaxOverscan) {
        return false;
    }

    // Distinguish borderless fullscreen from a normal maximized desktop app when the taskbar is
    // auto-hidden or absent on a secondary monitor (so rcWork == rcMonitor): in that case,
    // reject windows carrying a standard WS_CAPTION title bar.
    const bool work_matches_monitor =
        !c.work_rect.valid() ||
        (c.work_rect.left <= c.monitor_rect.left + kEdgeTol &&
         c.work_rect.top <= c.monitor_rect.top + kEdgeTol &&
         c.work_rect.right >= c.monitor_rect.right - kEdgeTol &&
         c.work_rect.bottom >= c.monitor_rect.bottom - kEdgeTol);
    if (work_matches_monitor && c.has_caption) return false;

    return true;
}

// Candidates must be ordered from highest Z-order (front-most) to lowest.
// Returns the best borderless fullscreen window handle ID, or 0 if none qualifies.
inline uint64_t pick_borderless_candidate(const std::vector<WindowCandidate>& z_order, uint32_t self_pid) {
    uint64_t best_fg_pref = 0;
    uint64_t best_fg_any = 0;
    uint64_t best_pref = 0;
    uint64_t best_any = 0;

    for (const auto& c : z_order) {
        if (self_pid != 0 && c.pid == self_pid) continue;
        if (!is_borderless_fullscreen(c)) continue;
        if (c.is_foreground && c.on_preferred_monitor && !best_fg_pref) best_fg_pref = c.id;
        else if (c.is_foreground && !best_fg_any) best_fg_any = c.id;
        if (c.on_preferred_monitor && !best_pref) best_pref = c.id;
        if (!best_any) best_any = c.id;
    }

    if (best_fg_pref) return best_fg_pref;
    if (best_fg_any) return best_fg_any;
    if (best_pref) return best_pref;
    return best_any;
}

inline bool should_autolock(const TriggerInput& in) {
    if (in.trigger == Trigger::LockButton) return true;
    if (in.explicit_cli_monitor) return false;
    if (!in.wants_gpu_output || !in.allow_auto_output) return false;

    const bool blocked_by_monitor = in.monitor_mode || in.wgc_monitor_fallback;
    if (in.trigger == Trigger::RendererSelect) {
        return blocked_by_monitor || in.active_is_dxgi;
    }
    // EffectEnable: auto-lock only when the user has not explicitly requested Whole Display
    // and is not explicitly using Desktop Duplication.
    if (in.user_chose_monitor || in.active_is_dxgi) return false;
    return blocked_by_monitor;
}

inline bool needs_window_lock_action(bool allow_auto_output,
                                     bool wants_gpu_output,
                                     bool monitor_mode,
                                     bool wgc_monitor_fallback,
                                     bool active_is_dxgi,
                                     bool blocker_mentions_monitor) {
    if (!allow_auto_output || !wants_gpu_output) return false;
    return monitor_mode || wgc_monitor_fallback || active_is_dxgi || blocker_mentions_monitor;
}

}  // namespace hexen::autolock
