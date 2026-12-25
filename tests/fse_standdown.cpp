#include "fse_standdown.hpp"

#include <cassert>
#include <cstdio>

int main() {
    using namespace hexen::fse;

    // 1. Window-locked mode: unrelated FSE app hides the panel, does NOT turn off the effect!
    {
        StandDownPolicy pol;
        StandDownInput in{};
        in.now_ms = 1000.0;
        in.fse_active = true;
        in.monitor_mode = false;
        in.effect_enabled = true;
        in.panel_visible = true;
        in.self_pid = 10;
        in.target_pid = 100;
        in.fg_pid = 200;  // unrelated app in FSE
        auto a = pol.evaluate(in);
        assert(a.hide_panel);
        assert(!a.disable_effect);
        assert(!a.standdown_capture);
        assert(!pol.auto_paused_effect());

        // Switching back to non-FSE restores panel after 2 clean polls.
        in.fse_active = false;
        in.panel_visible = false;
        in.fg_pid = 100;
        in.now_ms = 1500.0;
        assert(!pol.evaluate(in).restore_panel);
        in.now_ms = 2000.0;
        auto r = pol.evaluate(in);
        assert(r.restore_panel && !r.resume_effect);
    }

    // 2. Window-locked mode: target game in FSE pauses effect + hides panel;
    //    switching game to borderless for >= 2 s auto-resumes effect (once per PID!).
    {
        StandDownPolicy pol;
        StandDownInput in{};
        in.now_ms = 1000.0;
        in.fse_active = true;
        in.monitor_mode = false;
        in.effect_enabled = true;
        in.panel_visible = true;
        in.self_pid = 10;
        in.target_pid = 100;
        in.fg_pid = 100;
        auto a = pol.evaluate(in);
        assert(a.standdown_capture && a.disable_effect && a.hide_panel && a.warn_tray);
        assert(pol.auto_paused_effect());

        // Game drops out of FSE into small evicted window (NOT borderless): must NOT auto-resume!
        in.fse_active = false;
        in.effect_enabled = false;
        in.panel_visible = false;
        in.fg_is_borderless = false;
        for (int i = 0; i < 8; ++i) {
            in.now_ms += 500.0;
            auto b = pol.evaluate(in);
            assert(!b.resume_effect);
        }

        // Now user switches game to true Borderless Windowed: resumes after >= 2000 ms!
        in.fg_is_borderless = true;
        in.now_ms = 10000.0;
        assert(!pol.evaluate(in).resume_effect);  // t=0
        in.now_ms = 11500.0;
        assert(!pol.evaluate(in).resume_effect);  // t=1500 < 2000
        in.now_ms = 12000.0;
        auto res = pol.evaluate(in);              // t=2000 -> auto-resume!
        assert(res.resume_effect && res.clear_tray);

        // Anti-clash-loop guard: if the SAME PID enters FSE a second time, HexEn pauses again,
        // and does NOT auto-resume a second time for that PID!
        in.now_ms = 15000.0;
        in.fse_active = true;
        in.effect_enabled = true;
        auto a2 = pol.evaluate(in);
        assert(a2.standdown_capture && a2.disable_effect);

        in.fse_active = false;
        in.effect_enabled = false;
        in.fg_is_borderless = true;
        in.now_ms = 16000.0;
        assert(!pol.evaluate(in).resume_effect);
        in.now_ms = 19000.0;
        auto res2 = pol.evaluate(in);
        assert(!res2.resume_effect);  // capped at 1 auto-resume per PID!
        assert(res2.clear_tray);
    }

    // 3. If user manually toggles effect while paused, HexEn MUST NOT auto-resume it!
    {
        StandDownPolicy pol;
        StandDownInput in{};
        in.now_ms = 1000.0;
        in.fse_active = true;
        in.monitor_mode = true;
        in.fg_on_tracked_monitor = true;
        in.effect_enabled = true;
        in.self_pid = 10;
        in.fg_pid = 300;
        auto a = pol.evaluate(in);
        assert(a.disable_effect && pol.auto_paused_effect());

        // User manually toggles effect (e.g. decided to leave it off)
        pol.note_user_effect_toggle();
        in.fse_active = false;
        in.effect_enabled = false;
        in.fg_is_borderless = true;
        in.now_ms = 2000.0;
        assert(!pol.evaluate(in).resume_effect);
        in.now_ms = 5000.0;
        assert(!pol.evaluate(in).resume_effect);
    }

    // 4. Monitor mode: FSE app on a DIFFERENT monitor hides panel only and keeps effect ON;
    //    FSE app on the TRACKED monitor pauses effect!
    {
        StandDownPolicy pol;
        StandDownInput in{};
        in.now_ms = 1000.0;
        in.fse_active = true;
        in.monitor_mode = true;
        in.fg_on_tracked_monitor = false;  // other display!
        in.effect_enabled = true;
        in.panel_visible = true;
        in.self_pid = 10;
        in.fg_pid = 400;
        auto a = pol.evaluate(in);
        assert(a.hide_panel && !a.disable_effect && !a.standdown_capture);

        in.fg_on_tracked_monitor = true;   // same display!
        in.panel_visible = false;
        auto b = pol.evaluate(in);
        assert(b.disable_effect && b.standdown_capture && b.warn_tray);
    }

    std::printf("[fse_standdown] ALL TESTS PASSED\n");
    return 0;
}
