#include "borderless_autolock.hpp"

#include <cassert>
#include <cstdio>
#include <vector>

using namespace hexen::autolock;

namespace {

WindowCandidate make_borderless(uint64_t id, uint32_t pid, bool on_pref = true, bool fg = false) {
    WindowCandidate c{};
    c.id = id;
    c.pid = pid;
    c.visible = true;
    c.minimized = false;
    c.cloaked = false;
    c.is_shell = false;
    c.is_tool_window = false;
    c.has_caption = false;
    c.is_system_exe = false;
    c.is_foreground = fg;
    c.on_preferred_monitor = on_pref;
    c.window_rect = {0, 0, 2880, 1800};
    c.monitor_rect = {0, 0, 2880, 1800};
    c.work_rect = {0, 0, 2880, 1728};  // taskbar present at bottom
    return c;
}

void test_borderless_vs_maximized_and_shell() {
    // 1. Classic borderless fullscreen game covering full monitor -> accepted.
    auto game = make_borderless(101, 5000);
    assert(is_borderless_fullscreen(game));

    // 2. Borderless game that forgot to drop WS_CAPTION, still covers taskbar -> accepted.
    auto quirky_game = game;
    quirky_game.has_caption = true;
    assert(is_borderless_fullscreen(quirky_game));

    // 3. Normal maximized desktop app stops at rcWork (above taskbar) -> rejected.
    auto maximized = make_borderless(102, 5001);
    maximized.has_caption = true;
    maximized.window_rect = {-8, -8, 2888, 1736};  // stops above taskbar (bottom 1736 vs 1800)
    assert(!is_borderless_fullscreen(maximized));

    // 4. Maximized desktop app on monitor with auto-hide taskbar (work == monitor) + WS_CAPTION -> rejected.
    auto autohide_app = make_borderless(103, 5002);
    autohide_app.has_caption = true;
    autohide_app.work_rect = autohide_app.monitor_rect;
    assert(!is_borderless_fullscreen(autohide_app));

    // 5. True borderless game on auto-hide taskbar monitor (no WS_CAPTION) -> accepted.
    auto autohide_game = make_borderless(104, 5003);
    autohide_game.has_caption = false;
    autohide_game.work_rect = autohide_game.monitor_rect;
    assert(is_borderless_fullscreen(autohide_game));

    // 6. Shell, cloaked, minimized, tool window, system exe, multi-monitor span -> rejected.
    auto bad = game;
    bad.is_shell = true;
    assert(!is_borderless_fullscreen(bad));
    bad = game;
    bad.cloaked = true;
    assert(!is_borderless_fullscreen(bad));
    bad = game;
    bad.minimized = true;
    assert(!is_borderless_fullscreen(bad));
    bad = game;
    bad.is_tool_window = true;
    assert(!is_borderless_fullscreen(bad));
    bad = game;
    bad.is_system_exe = true;
    assert(!is_borderless_fullscreen(bad));
    bad = game;
    bad.window_rect = {0, 0, 5760, 1800};  // spans two monitors
    assert(!is_borderless_fullscreen(bad));

    // 7. System shell exe classification.
    assert(is_system_shell_exe("explorer.exe"));
    assert(is_system_shell_exe("shellexperiencehost.exe"));
    assert(!is_system_shell_exe("sandfall-win64-shipping.exe"));
    assert(!is_system_shell_exe("applicationframehost.exe"));  // UWP/Xbox games may use this
}

void test_z_order_selection() {
    constexpr uint32_t kSelfPid = 42;
    auto self_overlay = make_borderless(1, kSelfPid, true, true);
    auto desktop_max = make_borderless(2, 1000, true, false);
    desktop_max.has_caption = true;
    desktop_max.window_rect = {0, 0, 2880, 1728};
    auto bg_game_pref = make_borderless(3, 2000, true, false);
    auto bg_game_other = make_borderless(4, 2001, false, false);
    auto lower_game_pref = make_borderless(5, 2002, true, false);

    // Panel (self_pid) is foreground while borderless game sits behind it on preferred monitor.
    std::vector<WindowCandidate> z = {self_overlay, desktop_max, bg_game_other, bg_game_pref, lower_game_pref};
    assert(pick_borderless_candidate(z, kSelfPid) == 3);

    // If a borderless game is foreground on another monitor, foreground wins over background.
    z[2].is_foreground = true;
    assert(pick_borderless_candidate(z, kSelfPid) == 4);

    // Foreground on preferred monitor beats foreground on other monitor.
    z[3].is_foreground = true;
    assert(pick_borderless_candidate(z, kSelfPid) == 3);

    // No borderless windows -> 0.
    std::vector<WindowCandidate> none = {self_overlay, desktop_max};
    assert(pick_borderless_candidate(none, kSelfPid) == 0);
}

void test_trigger_policy() {
    TriggerInput in{};
    in.trigger = Trigger::EffectEnable;
    in.monitor_mode = true;
    in.wants_gpu_output = true;
    in.allow_auto_output = true;
    assert(should_autolock(in));

    // Explicit CLI --monitor must never auto-lock on EffectEnable or RendererSelect.
    in.explicit_cli_monitor = true;
    assert(!should_autolock(in));
    in.trigger = Trigger::RendererSelect;
    assert(!should_autolock(in));
    // Explicit LockButton still works.
    in.trigger = Trigger::LockButton;
    assert(should_autolock(in));

    // User explicitly chose Whole Display -> respect on EffectEnable, override on RendererSelect (DX12/Vulkan).
    in = {};
    in.monitor_mode = true;
    in.wants_gpu_output = true;
    in.allow_auto_output = true;
    in.user_chose_monitor = true;
    in.trigger = Trigger::EffectEnable;
    assert(!should_autolock(in));
    in.trigger = Trigger::RendererSelect;
    assert(should_autolock(in));

    // Compatible CPU output does not need auto-lock.
    in.wants_gpu_output = false;
    assert(!should_autolock(in));

    // Already locked onto a healthy window -> no auto-lock needed.
    in = {};
    in.wants_gpu_output = true;
    in.allow_auto_output = true;
    in.trigger = Trigger::RendererSelect;
    assert(!should_autolock(in));

    // WGC monitor fallback triggers auto-lock on both EffectEnable and RendererSelect.
    in.wgc_monitor_fallback = true;
    assert(should_autolock(in));
    in.trigger = Trigger::EffectEnable;
    assert(should_autolock(in));

    // Desktop duplication only overrides on RendererSelect or LockButton, not silent EffectEnable.
    in.wgc_monitor_fallback = false;
    in.active_is_dxgi = true;
    assert(!should_autolock(in));
    in.trigger = Trigger::RendererSelect;
    assert(should_autolock(in));

    // Needs-window-lock UI predicate.
    assert(needs_window_lock_action(true, true, true, false, false, false));
    assert(needs_window_lock_action(true, true, false, true, false, false));
    assert(needs_window_lock_action(true, true, false, false, true, false));
    assert(needs_window_lock_action(true, true, false, false, false, true));
    assert(!needs_window_lock_action(true, false, true, false, false, true));  // Compatible selected
    assert(!needs_window_lock_action(false, true, true, false, false, true));  // Hardware unqualified
    assert(!needs_window_lock_action(true, true, false, false, false, false)); // Already window-locked
}

}  // namespace

int main() {
    test_borderless_vs_maximized_and_shell();
    test_z_order_selection();
    test_trigger_policy();
    std::printf("[borderless_autolock] all tests passed\n");
    return 0;
}
