#pragma once

#include <cstdint>

namespace hexen::fse {

struct StandDownInput {
    double now_ms = 0.0;
    bool always_visible = false;
    bool fse_active = false;          // OS reports QUNS_RUNNING_D3D_FULL_SCREEN
    bool monitor_mode = false;        // true = whole-monitor capture (no locked target HWND)
    bool effect_enabled = false;
    bool panel_visible = false;
    uint32_t self_pid = 0;
    uint32_t target_pid = 0;          // locked game PID when !monitor_mode
    uint32_t fg_pid = 0;              // GetForegroundWindow() PID
    bool fg_on_tracked_monitor = true;// foreground window sits on tracked display
    bool fg_is_borderless = false;    // foreground window is visible, non-iconic, covers monitor bounds
};

struct StandDownAction {
    bool standdown_capture = false;   // suppress overlay window & tear down capture while target is FSE
    bool disable_effect = false;      // HexEn should turn effect OFF now
    bool resume_effect = false;       // HexEn auto-paused effect and game has been borderless >= 2 s
    bool hide_panel = false;          // hide topmost control panel now
    bool restore_panel = false;       // restore previously hidden control panel
    bool warn_tray = false;           // show/refresh FSE warning in system tray
    bool clear_tray = false;          // clear FSE warning in system tray
};

// Stateful policy governing Exclusive Fullscreen stand-down and guarded borderless auto-resume:
//   1. Always hides the topmost panel for ANY exclusive-fullscreen app on the PC.
//   2. Only turns off the enhancement effect when the foreground FSE app targets our capture:
//      - Window-locked mode (!monitor_mode): foreground PID matches target PID.
//      - Monitor mode (monitor_mode): foreground FSE window is on the tracked display.
//   3. If HexEn itself turned off the effect (and the user has not manually toggled it since),
//      automatically re-enables the effect once the game has stayed continuously non-FSE AND
//      borderless (covering monitor bounds) for >= 2.0 s, capped at 1 auto-resume per PID so a
//      flapping exclusive-fullscreen game can never enter a clash loop.
class StandDownPolicy {
public:
    static constexpr double kBorderlessResumeMs = 2000.0;
    static constexpr int kOtherAppClearPolls = 2;

    bool tray_active() const { return tray_active_; }
    bool hid_panel() const { return hid_panel_; }
    bool auto_paused_effect() const { return auto_paused_effect_; }
    uint32_t paused_pid() const { return paused_pid_; }
    bool watching() const {
        return tray_active_ || hid_panel_ || auto_paused_effect_ || paused_pid_ != 0;
    }

    void note_user_effect_toggle() {
        user_touched_effect_ = true;
        auto_paused_effect_ = false;
        borderless_since_ms_ = -1.0;
    }

    void note_user_panel_toggle() {
        hid_panel_ = false;
        clear_streak_ = 0;
    }

    void reset_all() {
        tray_active_ = false;
        hid_panel_ = false;
        auto_paused_effect_ = false;
        user_touched_effect_ = false;
        paused_pid_ = 0;
        auto_resumed_pid_ = 0;
        clear_streak_ = 0;
        borderless_since_ms_ = -1.0;
    }

    StandDownAction evaluate(const StandDownInput& in) {
        StandDownAction act{};
        const bool fse_now = !in.always_visible && in.fse_active;
        const bool fg_is_other = (in.fg_pid != 0 && in.fg_pid != in.self_pid);
        const bool fse_hits_target = fse_now && (
            in.monitor_mode
                ? in.fg_on_tracked_monitor
                : (in.target_pid != 0 && in.fg_pid == in.target_pid)
        );

        if (fse_now) {
            clear_streak_ = 0;
            borderless_since_ms_ = -1.0;
            if (fg_is_other) {
                if (paused_pid_ != in.fg_pid) {
                    paused_pid_ = in.fg_pid;
                }
            }
            // Always hide topmost panel for any exclusive-fullscreen app on the PC.
            if (in.panel_visible) {
                hid_panel_ = true;
                act.hide_panel = true;
            }
            // Only stand down / turn off the effect when the FSE app targets our capture!
            if (fse_hits_target) {
                act.standdown_capture = true;
                if (in.effect_enabled) {
                    act.disable_effect = true;
                    auto_paused_effect_ = true;
                    user_touched_effect_ = false;
                }
                if (!tray_active_ || act.disable_effect || act.hide_panel) {
                    tray_active_ = true;
                    act.warn_tray = true;
                }
            } else if (act.hide_panel && !tray_active_) {
                // Non-target FSE app on another monitor/window: panel hid cleanly; keep effect running!
            }
            return act;
        }

        // Not currently in exclusive fullscreen:
        if (!watching()) return act;

        const bool same_fse_game = (paused_pid_ != 0 && in.fg_pid == paused_pid_);
        if (same_fse_game) {
            clear_streak_ = 0;
            if (in.fg_is_borderless) {
                if (borderless_since_ms_ < 0.0) {
                    borderless_since_ms_ = in.now_ms;
                }
                if ((in.now_ms - borderless_since_ms_) >= kBorderlessResumeMs) {
                    if (tray_active_) {
                        tray_active_ = false;
                        act.clear_tray = true;
                    }
                    // Auto-resume ONLY if HexEn paused it, user did not toggle it manually,
                    // effect is still off, and we have not already auto-resumed this PID once.
                    if (auto_paused_effect_ && !user_touched_effect_ && !in.effect_enabled &&
                        auto_resumed_pid_ != paused_pid_) {
                        act.resume_effect = true;
                        auto_resumed_pid_ = paused_pid_;
                        auto_paused_effect_ = false;
                    }
                    paused_pid_ = 0;
                    borderless_since_ms_ = -1.0;
                }
            } else {
                // Game is non-FSE but NOT borderless (e.g. minimized or forced small window):
                // never auto-resume over an evicted window! Reset borderless timer.
                borderless_since_ms_ = -1.0;
            }
            return act;
        }

        // Different foreground app (user Alt+Tabbed away or exited the FSE game):
        // clear tray & restore panel after 2 clean ticks, but retain auto_paused_effect_
        // only if the game hasn't been switched away permanently? No — wait: if user
        // switched away to desktop/another app while game is still paused, wait for target
        // to return if window-locked, or clear paused_pid_ after 2 ticks.
        borderless_since_ms_ = -1.0;
        ++clear_streak_;
        if (clear_streak_ >= kOtherAppClearPolls) {
            if (tray_active_) {
                tray_active_ = false;
                act.clear_tray = true;
            }
            if (hid_panel_) {
                hid_panel_ = false;
                act.restore_panel = true;
            }
            // If window-locked and auto_paused_effect_ is pending for target_pid,
            // keep paused_pid_ only when target_pid matches so returning to the borderless
            // game later can still auto-resume; otherwise clear paused_pid_.
            if (!(auto_paused_effect_ && !user_touched_effect_ && !in.monitor_mode &&
                  in.target_pid != 0 && paused_pid_ == in.target_pid)) {
                paused_pid_ = 0;
                auto_paused_effect_ = false;
            }
            clear_streak_ = 0;
        }
        return act;
    }

private:
    bool tray_active_ = false;
    bool hid_panel_ = false;
    bool auto_paused_effect_ = false;
    bool user_touched_effect_ = false;
    uint32_t paused_pid_ = 0;
    uint32_t auto_resumed_pid_ = 0;
    int clear_streak_ = 0;
    double borderless_since_ms_ = -1.0;
};

}  // namespace hexen::fse
