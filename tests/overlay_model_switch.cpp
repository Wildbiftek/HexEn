// Exercise the actual worker without adding failure-injection switches to the game binary.
// Drive a real hidden Win32 window, with Explorer calls replaced in this test only.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
static NOTIFYICONDATAW last_icon{};
static unsigned adds=0, deletes=0, versions=0, popup_result=0;
static bool fail_add=false, old_shell=false;
static BOOL WINAPI mock_icon(DWORD op, NOTIFYICONDATAW* icon) {
    last_icon=*icon;
    if (op==NIM_ADD) { ++adds; return !fail_add; }
    if (op==NIM_DELETE) ++deletes;
    if (op==NIM_SETVERSION) { ++versions; return !old_shell; }
    return TRUE;
}
static BOOL WINAPI mock_menu(HMENU menu,UINT,int,int,HWND,LPTPMPARAMS) {
    // Check the requested item exists and can actually be selected.
    const UINT flags=GetMenuState(menu,popup_result,MF_BYCOMMAND);
    return (flags!=UINT(-1) && !(flags & (MF_DISABLED|MF_GRAYED))) ? popup_result : 0;
}
#define Shell_NotifyIconW mock_icon
#define TrackPopupMenuEx mock_menu
#include "overlay_tray.hpp"
#undef TrackPopupMenuEx
#undef Shell_NotifyIconW
#define wmain overlay_entry_for_test
#include "universal_hexagon_overlay.cpp"
#undef wmain

static void require_switch(bool ok, const char* msg) {
    if (!ok) throw std::runtime_error(msg);
}

// Synthetic SM2 data. Never create or alter the real HWiNFO mapping.
static void check_tray() {
    using T = HexEnTray;
    require_switch(T::interactive(false,0,0,false) && T::interactive(true,0,0,false)
                   && T::interactive(false,0,0,true), "missing interactive notification icon");
    require_switch(!T::interactive(false,5,0,false) && !T::interactive(false,0,10,true),
                   "timed probe claimed the interactive tray");
    std::atomic<bool> enabled{false};
    std::vector<T::Action> actions;
    auto note = [&](T::Action a){ actions.push_back(a); };
    T tray;
    tray.capture_summary=[] { return std::wstring(L"Window WGC"); };
    tray.start(enabled,note);
    HWND hwnd=last_icon.hWnd;
    const auto callback=last_icon.uCallbackMessage;
    require_switch(IsWindow(hwnd) && !IsWindowVisible(hwnd) && last_icon.hIcon &&
                   wcsstr(last_icon.szTip,L"Paused"), "tray start state");
    SendMessageW(hwnd,callback,0,MAKELPARAM(NIN_SELECT,1));
    SendMessageW(hwnd,callback,0,MAKELPARAM(NIN_KEYSELECT,1));
    popup_result=T::Toggle;
    SendMessageW(hwnd,callback,0,MAKELPARAM(WM_CONTEXTMENU,1));
    enabled=true;
    tray.refresh();
    require_switch(wcsstr(last_icon.szTip,L"Enabled"),"tray activation");
    SendMessageW(hwnd,RegisterWindowMessageW(L"TaskbarCreated"),0,0);
    require_switch(adds==2 && versions==2,"Explorer restart");
    for (auto action : {T::Compact,T::Retry,T::LockGame,T::Monitor,T::AutoCapture,T::WindowsCapture,T::Duplication}) {
        popup_result=action;
        SendMessageW(hwnd,callback,0,MAKELPARAM(WM_CONTEXTMENU,1));
        require_switch(actions.back()==action,"tray capture or layout action not dispatched");
        actions.pop_back();
    }
    popup_result=T::Import;
    SendMessageW(hwnd,callback,0,MAKELPARAM(WM_CONTEXTMENU,1));
    popup_result=T::Exit;
    SendMessageW(hwnd,callback,0,MAKELPARAM(WM_CONTEXTMENU,1));
    require_switch(actions==std::vector<T::Action>{T::Panel,T::Panel,T::Toggle,T::Import,T::Exit},"tray dispatch");
    tray.close();
    require_switch(!IsWindow(hwnd) && deletes==1,"stale tray icon");
    T setup;
    setup.start(enabled,note,true);
    require_switch(wcsstr(last_icon.szTip,L"import weights"),"setup tooltip");
    popup_result=T::Toggle;
    SendMessageW(last_icon.hWnd,callback,0,MAKELPARAM(WM_CONTEXTMENU,1));
    require_switch(actions.back()==T::Exit,"setup cannot toggle without a model");
    popup_result=T::Import;
    SendMessageW(last_icon.hWnd,callback,0,MAKELPARAM(WM_CONTEXTMENU,1));
    require_switch(actions.back()==T::Import,"setup can import without a model");
    setup.close();
    old_shell=true;
    T legacy;
    legacy.start(enabled,note);
    SendMessageW(last_icon.hWnd,callback,1,WM_LBUTTONUP);
    require_switch(actions.back()==T::Panel,"legacy click");
    legacy.close();
    fail_add=true;
    bool rejected=false;
    try { T missing; missing.start(enabled,note); }
    catch (const std::runtime_error&) { rejected=true; }
    require_switch(rejected && !IsWindow(last_icon.hWnd), "invisible tray worker");
}

static void check_power_reader() {
    SYSTEM_BATTERY_STATE battery{};
    battery.BatteryPresent = battery.Discharging = TRUE;
    battery.Rate = static_cast<DWORD>(-12345);
    require_switch(overlay_extras::discharge_mw(battery) == 12345, "signed battery rate");
    battery.AcOnLine = TRUE;
    require_switch(!overlay_extras::discharge_mw(battery), "AC power is not battery discharge");
    battery.AcOnLine = FALSE;
    for (LONG value : {LONG_MIN, -1L, 0L, 20000L}) {
        battery.Rate = static_cast<DWORD>(value);
        require_switch(!overlay_extras::discharge_mw(battery), "invalid discharge rate");
    }
    using namespace hexen_hwinfo;
    for (unsigned ver : {1u,2u}) {
        size_t ss = ver==1 ? 264 : 392, rs = ver==1 ? 316 : 444;
        std::vector<uint8_t> b(48+ss+3*rs);
        auto put = [&](size_t pos, auto v) { std::memcpy(b.data()+pos,&v,sizeof v); };
        std::memcpy(b.data(),"HWiS",4);
        put(4,ver); put(8,1u); put(12,int64_t(1000)); put(20,48u); put(24,uint32_t(ss)); put(28,1u);
        put(32,uint32_t(48+ss)); put(36,uint32_t(rs)); put(40,3u); put(44,2000u);
        put(48,700u); put(52,1u);
        auto row = [&](unsigned id, const char* text, const char* unit, double value) {
            size_t off=48+ss+id*rs;
            put(off,5u); put(off+8,id); put(off+284,value);
            std::strcpy(reinterpret_cast<char*>(b.data()+off+12),text);
            std::strcpy(reinterpret_cast<char*>(b.data()+off+268),unit);
        };
        row(0,"NPU Power","mW",1234);
        row(1,"SoC Power","W",7.8);
        row(2,"CPU Package Power","W",2.1);
        auto get = [&] { return parse(b.data(),b.size(),1001); };
        auto s = get();
        auto n = hexen_hwinfo::select(s,true,""), soc = hexen_hwinfo::select(s,false,"");
        require_switch(n && soc && std::abs(n->watts-1.234)<1e-6 && soc->watts==7.8, "power rail mix-up");
        require_switch(!hexen_hwinfo::select(s,true,"bad-id"), "invalid sensor ID");
        row(2,"NPU Power","W",1.4);
        s=get();
        require_switch(!hexen_hwinfo::select(s,true,"") && hexen_hwinfo::select(s,true,"700-1-2"),
                       "ambiguous NPU sensor");
        require_switch(parse(b.data(),b.size(),1050).power.empty(), "stale data");
        require_switch(parse(b.data(),b.size()-1,1000).power.empty(), "truncated data");
        row(0,"NPU Power","W",NAN); row(1,"SoC Power","V",4); row(2,"NPU Power","W",-1);
        require_switch(get().power.empty(), "invalid reading");
        put(40,UINT32_MAX);
        require_switch(get().power.empty(), "untrusted reading count");
    }
}

static void check_switches(const fs::path& root) {
    OverlayState st;
    st.families = {{"good", "Good", root / "good"}, {"metadata", "Bad JSON", root / "metadata"},
                   {"missing", "Missing", root / "missing"}, {"weights", "Bad engine", root / "weights"},
                   {"other", "Other", root / "other"}};
    constexpr int w = 640, h = 360;
    int loaded = 0;
    auto model = std::make_unique<WorkerModel>(root / "good", st, w, h);
    int selected = 0;
    load_presets_metadata(root / "good", "1x_320", st.presets, selected, st.panel_header_title, st.model_title);
    st.active_preset_idx.store(selected);
    st.num_presets.store(int(st.presets.size()));
    const auto title = st.model_title;
    const auto count = st.presets.size();
    returnal_fast::ThreadPool pool(2);
    auto render = [&] {
        std::vector<uint8_t> src(w*h*4, 128), dst(w*h*4);
        double a = 0, b = 0, c = 0, d = 0;
        std::atomic<uint64_t> calls{0};
        model->engine.run_unified_sync(st.active_preset_idx.load(), src.data(), w, h, w*4, dst.data(), w*4,
                                       255, 1, 0, false, pool, a, b, c, d, calls);
        return dst;
    };
    const auto baseline = render();
    for (int idx : {1, 2, 3}) {
        st.active_family_idx.store(idx);
        require_switch(!switch_worker_model(st, model, loaded, idx, w, h), "broken model was accepted");
        require_switch(model && &model->engine.hex == &model->hex && !st.family_switching.load(),
                       "invalid restored session/engine pair");
        require_switch(loaded == 0 && st.active_family_idx.load() == 0 && st.active_preset_idx.load() == selected &&
                       st.model_title == title && st.presets.size() == count, "failed switch changed selection");
        require_switch(render() == baseline, "rollback changed rendered output");
    }
    st.active_family_idx.store(4);
    require_switch(switch_worker_model(st, model, loaded, 4, w, h) && loaded == 4 &&
                   !st.family_switching.load() && render() == baseline, "valid retry failed");
    // Simulate a newer click arriving before the failed request rolls back.
    st.active_family_idx.store(0);
    require_switch(!switch_worker_model(st, model, loaded, 2, w, h) && st.active_family_idx.load() == 0 &&
                   loaded == 4 && model->hex.model_dir == root / "other", "lost newer request or wrong rollback");
}

static void check_double_failure(const fs::path& root) {
    // Only touch the test runner's disposable folder. copy_file refuses to overwrite.
    const auto dir = root / "rollback";
    fs::copy_file(root / "good" / "session.json", dir / "session.json");
    OverlayState st;
    st.families = {{"rollback", "Initial", dir}, {"missing", "Bad", root / "missing"}};
    st.num_families.store(2);
    st.enabled.store(false);
    std::thread worker([&] { run_worker(st, dir, 2, true); });
    const double deadline = now_ms() + 30000;
    while (!st.stop.load() && !st.num_presets.load() && now_ms() < deadline) Sleep(5);
    std::error_code ec;
    fs::rename(dir / "session.json", dir / "unavailable.json", ec);
    st.active_family_idx.store(1);
    st.notify_worker();
    while (!st.stop.load() && now_ms() < deadline) Sleep(5);
    const bool stopped = st.stop.exchange(true);
    st.notify_worker();
    worker.join();
    require_switch(!ec && stopped && !st.family_switching.load(), "double failure did not stop cleanly");
    require_switch(st.recovery_events.load() == 0 && !st.dcomp_ready.load(), "attempted display recovery");
    require_switch(st.worker_error.find("Model switch failed") != std::string::npos &&
                   st.worker_error.find("Restoring previous model failed") != std::string::npos,
                   "missing worker failure diagnostics");
}

static void check_local_motion_control(const fs::path& root) {
    unified_panel::OverlayControlPanel panel;
    unified_panel::PanelHooks hooks;
    OverlayState state;
    state.prefs_path = root / "motion_prefs.json";
    state.current_app_exe = "test-motion.exe";
    state.current_app_pinned = true;
    auto& enabled = state.local_motion;
    require_switch(enabled, "local motion default");
    enabled=false; // exercise the off-to-on transition first
    bool sync = true;
    hooks.get_local_motion = [&] { return enabled.load(); };
    hooks.set_local_motion = [&](bool v) { enabled = v; save_overlay_prefs(state); };
    hooks.get_sync = [&] { return sync; };
    hooks.set_sync = [&](bool v) { sync = v; };
    hooks.get_telemetry = [] { return unified_panel::PanelTelemetry{}; };
    panel.create(GetModuleHandleW(nullptr), {}, {}, std::move(hooks), false);
    auto click = [&](const RECT& rc) {
        SendMessageW(panel.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
                     MAKELPARAM((rc.left+rc.right)/2, (rc.top+rc.bottom)/2));
    };
    RECT tools{}, motion{}, mode{};
    require_switch(panel.find_motion_rect(tools,true) && !panel.find_motion_rect(motion,false),
                   "local motion must be in Tools");
    click(tools);
    require_switch(panel.find_motion_rect(motion,false) && motion.bottom < panel.panel_height(),
                   "local motion button missing");
    const auto before = panel.debug_paint_signature();
    click(motion);
    require_switch(enabled && sync && panel.debug_paint_signature()!=before, "motion changed sync or failed to repaint");
    const auto saved = read_json(state.prefs_path);
    require_switch(saved.at("local_motion").get<bool>(), "motion preference not saved");
    require_switch(panel.find_sync_checkbox_rect(mode), "missing sync switch");
    click(mode);
    require_switch(enabled && !sync, "motion selection lost on mode change");
    click(motion);
    require_switch(!enabled && !sync, "could not disable local motion");
    require_switch(!read_json(state.prefs_path).at("local_motion").get<bool>(), "motion preference stuck on");
    panel.destroy();
    using P = overlay_extras::AppProfileEntry;
    apply_app_profile(state, state.current_app_exe, P::from_json(saved.at("app_profiles").at(state.current_app_exe)));
    require_switch(enabled, "profile lost motion selection");
    apply_app_profile(state, "legacy.exe", P::from_json(Json::object()));
    require_switch(enabled, "legacy profile lost the local motion default");
}

static void check_sync_override(const fs::path& root) {
    for (bool requested : {false,true}) {
        OverlayState st;
        st.prefs_path=root/"sync_prefs.json";
        st.saved_sync=!requested;
        st.sync_override=true;
        st.sync_mode=requested;
        st.current_app_exe="profile.exe";
        st.current_app_pinned=true;
        auto& profile=st.app_profiles[st.current_app_exe];
        profile.sync_mode=!requested;
        profile.strength_pct=85;
        apply_app_profile(st,st.current_app_exe,profile);
        require_switch(st.sync_mode==requested && st.strength_pct==85,"mode override lost or other profile settings skipped");
        save_overlay_prefs(st);
        const auto saved=read_json(st.prefs_path);
        require_switch(saved.at("sync_mode")==!requested &&
                       saved.at("app_profiles").at(st.current_app_exe).at("sync_mode")==!requested,
                       "launch override leaked to disk");
        st.current_app_exe="other.exe";
        st.current_app_pinned=false;
        st.monitor_mode=true;
        toggle_pin_current_app(st);
        require_switch(st.app_profiles.at("other.exe").sync_mode==!requested,"pin leaked temporary override");
        st.current_app_exe="new.exe";
        st.current_app_pinned=false;
        st.monitor_mode=false;
        save_overlay_prefs(st);
        require_switch(st.app_profiles.at(st.current_app_exe).sync_mode==!requested,
                       "new profile inherited temporary override");
        st.select_sync(!requested);
        st.select_sync(requested);
        save_overlay_prefs(st);
        require_switch(!st.sync_override && read_json(st.prefs_path).at("sync_mode")==requested &&
                       st.app_profiles.at(st.current_app_exe).sync_mode==requested,"user change did not save");
        apply_app_profile(st,"profile.exe",st.app_profiles.at("profile.exe"));
        require_switch(st.sync_mode!=requested,"profile restore after user mode choice");
    }
}

static void check_display_controls(const fs::path& root) {
    using namespace unified_panel;
    using T = overlay_extras::ImageTuning;
    OverlayState state;
    state.prefs_path=root/"display.json";
    state.current_app_exe="example.exe";
    state.current_app_pinned=true;
    OverlayControlPanel panel;
    state.panel_ptr=&panel;
    int saves=0, preset=0;
    HexEnTray::Action command=HexEnTray::Panel;
    PanelHooks hooks;
    hooks.set_compact=[&](bool value) { state.compact_panel.store(value); };
    hooks.get_image=[&] { return state.image.load(); };
    hooks.set_image=[&](T value) { state.image.store(value); };
    hooks.get_strength=[&] { return state.strength_pct.load(); };
    hooks.preview_strength=[&](int value) { state.strength_pct.store(value); };
    hooks.get_preset=[&] { return preset; };
    hooks.set_preset=[&](int p) { preset=p; };
    hooks.save_settings=[&] { ++saves; save_overlay_prefs(state); };
    hooks.capture=[&](HexEnTray::Action action) { command=action; };
    hooks.get_local_motion=[&] { return state.local_motion.load(); };
    hooks.set_local_motion=[&](bool v) { state.local_motion=v; };
    hooks.get_share_cpu=[&] { return state.share_cpu.load(); };
    hooks.set_share_cpu=[&](bool v) { state.share_cpu=v; save_overlay_prefs(state); };
    state.stall_requested=state.saved_stall;
    hooks.get_stall=[&] { return state.stall_requested.load(); };
    hooks.set_stall=[&](bool value) {
        state.saved_stall=value;
        state.stall_requested=value;
        save_overlay_prefs(state);
    };
    hooks.set_wgc_policy=[&](int value) {
        state.wgc_policy=value;
        state.saved_wgc_policy=value;
        save_overlay_prefs(state);
    };
    panel.create(GetModuleHandleW(nullptr),{{"a"},{"b"}},{},std::move(hooks),false);
    auto find=[&](const char* label) {
        RECT r{};
        require_switch(panel.find_button(label,r) && r.right<=panel.panel_width() &&
                       r.bottom<=panel.panel_height(),label);
        return r;
    };
    auto click=[&](const char* label) {
        const auto r=find(label);
        const LPARAM pt=MAKELPARAM((r.left+r.right)/2,(r.top+r.bottom)/2);
        SendMessageW(panel.hwnd(),WM_LBUTTONDOWN,MK_LBUTTON,pt);
        SendMessageW(panel.hwnd(),WM_LBUTTONUP,0,pt);
    };
    click("Compact");
    require_switch(state.compact_panel && panel.panel_width()==284 && panel.panel_height()==246,"compact dimensions");
    require_switch(find("Expand").bottom + 26 <= find("Effect").top &&
                   find("Capture").bottom < panel.panel_height(), "compact grip or footer overlaps");
    click("<");
    require_switch(preset==1,"previous preset did not wrap");
    click(">");
    require_switch(preset==0,"next preset did not wrap");
    panel.set_mini_mode(true);
    panel.set_mini_mode(false);
    require_switch(panel.is_compact() && panel.panel_width()==284,"pill lost compact layout");
    click("Strength");
    require_switch(state.strength_pct<100 && state.strength_pct>10 && saves==1,"compact strength");
    click("Image");
    require_switch(!state.compact_panel && !panel.is_compact(),"image page did not expand");
    const RECT r=find("Lighting");
    SendMessageW(panel.hwnd(),WM_LBUTTONDOWN,MK_LBUTTON,MAKELPARAM(r.left+2,r.top+2));
    require_switch(state.image.load().lighting==0 && saves==1,"premature slider persist");
    SendMessageW(panel.hwnd(),WM_MOUSEMOVE,MK_LBUTTON,MAKELPARAM(r.right+70,r.top));
    SendMessageW(panel.hwnd(),WM_LBUTTONUP,0,MAKELPARAM(r.right+70,r.top));
    require_switch(state.image.load().lighting==150 && saves==2,"drag release");
    click("Color"); click("Detail"); click("Highlight guard");
    auto selected=state.image.load();
    require_switch(selected.color<100 && selected.detail<100 && selected.highlights>0,"image slider ranges");
    const auto j=read_json(state.prefs_path);
    require_switch(overlay_extras::read_image(j)==selected &&
        overlay_extras::AppProfileEntry::from_json(j.at("app_profiles").at("example.exe")).image==selected,
        "display tuning did not persist");
    require_switch(overlay_extras::read_image(Json::object())==T{},"legacy tuning defaults");
    click("Store A"); click("Reset tuning");
    require_switch(state.image.load()==T{},"reset failed");
    click("Swap A/B");
    require_switch(state.image.load()==selected,"stored tuning lost");
    const auto guard=find("Highlight guard");
    SendMessageW(panel.hwnd(),WM_RBUTTONDOWN,MK_RBUTTON,MAKELPARAM(guard.left+12,guard.top+9));
    auto expected=selected;
    expected.highlights=0;
    require_switch(state.image.load()==expected,"single-slider reset changed unrelated controls");
    SendMessageW(panel.hwnd(),WM_LBUTTONDOWN,MK_LBUTTON,MAKELPARAM(r.left+2,r.top+2));
    apply_app_profile(state,"next.exe",overlay_extras::AppProfileEntry{});
    SendMessageW(panel.hwnd(),WM_LBUTTONUP,0,MAKELPARAM(r.right,r.top));
    require_switch(state.image.load()==T{},"old drag overwritten new profile");
    click("Tools");
    require_switch(find("Local motion").right<find("Share CPU").left, "CPU control overlaps");
    click("Share CPU");
    require_switch(state.share_cpu && state.local_motion && read_json(state.prefs_path).at("share_cpu")==true,
                   "CPU policy persistence");
    click("Share CPU");
    require_switch(!state.share_cpu, "CPU policy reset");
    click("Capture"); click("Retry capture");
    require_switch(command==HexEnTray::Retry,"retry command");
    click("System");
    require_switch(state.wgc_policy==0,"system timing");
    click("Always");
    require_switch(state.wgc_policy==2,"responsive window timing");
    click("Adaptive");
    require_switch(state.wgc_policy==3 && read_json(state.prefs_path).at("wgc_interval_policy")==3,"adaptive window timing");
    click("Eco");
    require_switch(state.wgc_policy==4 && read_json(state.prefs_path).at("wgc_interval_policy")==4,"eco window timing");
    click("Async only");
    require_switch(state.stall_requested,"stall refresh startup");
    click("Stall-aware refresh");
    require_switch(!state.stall_requested && read_json(state.prefs_path).at("stall_refresh")==false,"saved stall off");
    click("Stall-aware refresh");
    require_switch(state.stall_requested && read_json(state.prefs_path).at("stall_refresh")==true,"saved stall on");
    require_switch(state.wgc_policy==1 && read_json(state.prefs_path).at("wgc_interval_policy")==1,"automatic window timing");
    click("DXGI");
    require_switch(command==HexEnTray::Duplication,"DXGI command");
    state.dcomp_ready.store(true);
    state.should_capture.store(true);
    const auto gen=state.target_generation.load();
    state.invalidate_capture();
    require_switch(!state.dcomp_ready && state.target_generation==gen+1,"retarget reused old display");
    state.capture_error("mock timeout");
    require_switch(state.capture_status().find("Retrying")!=std::string::npos,"lost retry status");
    state.capture_route="Window WGC";
    state.first_frame_ms.store(12);
    state.last_frame_at.store(now_ms());
    state.dcomp_ready.store(true);
    require_switch(state.capture_status().find("live")!=std::string::npos &&
                   state.capture_report().at("last_error")=="mock timeout","historical error hid recovery");
    ComPtr<FrameSignal> signal;
    signal.Attach(new FrameSignal);
    signal->Invoke(static_cast<Capture::IGraphicsCaptureItem*>(nullptr),nullptr);
    require_switch(signal->closed && WaitForSingleObject(signal->handle,0)==WAIT_OBJECT_0,"target closure did not wake capture");
    panel.destroy();
}

static void check_admission_recovery() {
    {
        PresentAdmission::Stats audit;
        PresentAdmission gate(audit);
        gate.event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        require_switch(gate.event!=nullptr,"poll test event");
        gate.acquire(true,now_ms(),false,false,2,nullptr,true);
        gate.acquire(true,now_ms(),false,false,2,nullptr,true);
        require_switch(gate.overlapping && !gate.admitted && audit.immediate_checks==1 &&
                       audit.immediate_busy==1 && !audit.timeouts,"poll spent twice or granted a slot");
        SetEvent(gate.event);
        gate.acquire(true,now_ms(),true,false,2,nullptr,true);
        require_switch(gate.admitted && !gate.overlapping && audit.waits==2 &&
                       audit.immediate_checks==1,"upload did not acquire the slot exactly once");
        gate.presented();
        SetEvent(gate.event);
        gate.acquire(true,now_ms(),false,false,2,nullptr,true);
        require_switch(gate.admitted && audit.immediate_checks==2 && audit.immediate_busy==1,
                       "available permit not retained");
    }
    {
        PresentAdmission::Stats stats;
        PresentAdmission gate(stats,true);
        gate.observer=std::make_unique<SlotObserver>();
        HANDLE dxgi=CreateSemaphoreW(nullptr,2,2,nullptr);
        require_switch(dxgi!=nullptr,"test slot semaphore");
        gate.observer->start(dxgi);
        gate.event=gate.observer->ready;
        for (int i=0;i<2;++i) {
            gate.acquire(true,now_ms(),true);
            require_switch(gate.admitted && gate.try_redraw(),"missing observed permit");
            gate.presented();
            require_switch(gate.last_wake>0 && gate.last_wake<=gate.last_present,"bad slot timestamp");
        }
        require_switch(!gate.try_redraw(),"observer duplicated a permit");
        ReleaseSemaphore(dxgi,1,nullptr);
        gate.acquire(true,now_ms(),true);
        require_switch(gate.admitted && stats.waits==3 && !stats.fallback,"lost third permit");
        gate.presented();
        gate.reset(); // Must cancel even if the next permit never arrives.
    }
    {
        PresentAdmission::Stats audit;
        PresentAdmission optional(audit);
        require_switch(!optional.try_redraw(),"missing event granted redraw");
        optional.event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        require_switch(optional.event!=nullptr,"optional admission event");
        optional.overlapping=true;
        require_switch(!optional.try_redraw() && optional.overlapping && !optional.admitted &&
                       audit.waits==0 && !audit.timeouts,"busy slot consumed a redraw");
        SetEvent(optional.event);
        optional.recovering=true;
        require_switch(!optional.try_redraw(),"redraw consumed recovery signal");
        optional.recovering=false;
        require_switch(optional.try_redraw() && optional.try_redraw() && !optional.overlapping &&
                       audit.waits==1 && audit.overlap_uploads==1 && audit.overlap_ready==1,
                       "redraw failed to use exactly one slot");
        optional.presented();
        require_switch(!optional.try_redraw(),"redraw reused a spent slot");
    }
    PresentAdmission::Stats stats;
    PresentAdmission gate(stats);
    gate.event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
    require_switch(gate.event!=nullptr,"test admission event");
    const double begin=now_ms();
    gate.acquire(true,begin,true,true);
    require_switch(gate.event && !gate.admitted && gate.recovering &&
                   stats.timeouts==1 && stats.fallback==1,"timeout discarded admission event");
    require_switch(stats.slow.size()==1 && stats.slow[0].start_s>=0 && stats.slow[0].duration_ms>=80 &&
                   stats.slow[0].before_upload && stats.slow[0].after_redraw && stats.slow[0].timed_out,
                   "incorrect presentation timeout timing");
    gate.presented();
    gate.acquire(true);
    require_switch(stats.waits==1 && !gate.admitted && stats.timeouts==1,"blocked again during recovery");
    SetEvent(gate.event);
    gate.acquire(true,begin);
    gate.acquire(true,begin);
    require_switch(gate.admitted && !gate.recovering && stats.recovered==1 &&
                   stats.waits==2,"did not recover exactly one admission");
    require_switch(stats.slow.size()==2 && stats.slow[1].recovered && !stats.slow[1].timed_out,
                   "recovery wait was not recorded");
    gate.presented();
    SetEvent(gate.event);
    gate.acquire(true);
    require_switch(gate.admitted && stats.waits==3 && stats.recovered==1,"admission after recovery");
    gate.presented();
    gate.acquire(true,begin,false,false,2);
    require_switch(gate.overlapping && !gate.admitted && !gate.recovering &&
                   stats.overlaps==1 && stats.timeouts==1 && stats.fallback==1,
                   "early budget expiry bypassed admission");
    gate.acquire(true,begin,false,false,2);
    require_switch(stats.waits==4 && stats.overlaps==1,"spent early budget twice");
    SetEvent(gate.event);
    gate.acquire(true,begin,true,false,2);
    require_switch(!gate.overlapping && gate.admitted && stats.overlap_uploads==1 &&
                   stats.waits==5 && stats.timeouts==1,"did not acquire before upload");
    gate.presented();
    gate.acquire(true,begin,false,false,2);
    gate.acquire(true,begin,true,false,2);
    require_switch(!gate.admitted && gate.recovering && stats.overlap_uploads==2 &&
                   stats.timeouts==2 && stats.slow.back().before_upload &&
                   stats.slow.back().timed_out,"late failure was hidden");
    gate.reset();
    require_switch(!gate.event && !gate.admitted && !gate.recovering && !gate.overlapping,"recovery state leaked");
    gate.event=CreateEventW(nullptr,FALSE,TRUE,nullptr);
    HANDLE copy=CreateEventW(nullptr,TRUE,TRUE,nullptr);
    require_switch(gate.event && copy,"test competition events");
    gate.overlapping=true;
    require_switch(gate.acquire(true,begin,true,false,0,copy) && !gate.admitted &&
                   gate.overlapping && WaitForSingleObject(copy,0)==WAIT_OBJECT_0,
                   "simultaneous signals did not prioritize the newer copy");
    ResetEvent(copy);
    require_switch(!gate.acquire(true,begin,true,false,0,copy) && gate.admitted &&
                   !gate.overlapping && stats.races==2 && stats.copy_wins==1,
                   "copy win consumed the admission slot");
    CloseHandle(copy);
}

static void check_late_policy() {
    AsyncTeacherRunner runner;
    std::unique_lock<std::mutex> lock(runner.mu);
    runner.paused = false;
    runner.disp_effect = std::make_shared<PublishedEffect>();
    runner.disp_seq = runner.ready_seq = 1;
    runner.pending_seq = 2;
    runner.last_hex_ms = 14;
    runner.pending_capture_ms = now_ms() - 16;
    runner.catch_near_ready(lock, 30);
    runner.pending_capture_ms = now_ms() - 3;
    runner.catch_near_ready(lock, 0);
    runner.pending_capture_ms = now_ms() - 50;
    runner.catch_near_ready(lock, 0);
    require_switch(!runner.late_checks, "waited for capped, early or late work");
    for (int i=0; i<3; ++i) {
        runner.pending_capture_ms = now_ms() - 16;
        runner.catch_near_ready(lock, 0);
    }
    require_switch(runner.late_checks==3 && runner.late_skip==60 && !runner.late_hits,
                   "missing wait backoff");
    runner.catch_near_ready(lock, 0);
    require_switch(runner.late_checks==3 && runner.late_skip==59, "ignored backoff");
}

static void check_pan_recovery() {
    using Engine=universal_teacher::UniversalTeacherEngine;
    constexpr int w=256,h=160;
    Engine engine(Engine::CompositorCanvasTag{},w,h);
    std::vector<float> ref(w*h*3), cur(ref.size());
    unsigned seed=4317;
    auto noise=[&] {
        seed=seed*1664525u+1013904223u;
        return float(seed>>16)/65535.f;
    };
    int dx=0,dy=0,recoveries=0;
    bool recovered=false;
    for (int n=0;n<24;++n) {
        for (auto& v:ref) v=noise();
        for (auto& v:cur) v=noise();
        require_switch(!engine.align_display(ref,cur,dx,dy,true,pan::Mode::Legacy,&recovered) &&
                       !recovered && !dx && !dy,"pan recovery accepted an unrelated scene");
        const int sx=n&1 ? 5 : -5, sy=n&2 ? -3 : 3;
        for (int y=4;y<h-4;++y) for (int x=6;x<w-6;++x)
            for (int c=0;c<3;++c) cur[(y*w+x)*3+c]=ref[((y-sy)*w+x-sx)*3+c];
        // Occlude the original sparse landmarks with unrelated colors.
        for(int k=0;k<8;++k) {
            int x=w*(2*k+3)/20, y=h*(2*((k*3)%8)+3)/20;
            for(int c=0;c<3;++c) cur[(y*w+x)*3+c]=noise();
        }
        if (engine.align_display(ref,cur,dx,dy,true)) continue;
        require_switch(engine.align_display(ref,cur,dx,dy,true,pan::Mode::Legacy,&recovered) &&
                       recovered && dx==sx && dy==sy,"verified pan not recovered");
        ++recoveries;
    }
    require_switch(recoveries>0,"pan test did not exercise recovery");
    cur.clear();
    require_switch(!engine.align_display(ref,cur,dx,dy,true,pan::Mode::Legacy,&recovered) && !recovered,
                   "pan recovery accepted an incomplete proxy");
}

static void check_capture_timing() {
    using T = SessionTelemetry;
    require_switch(T::capture_lead(1000,1003)==3 && T::capture_lead(0,1003)<0 &&
                   T::capture_lead(1004,1003)<0 && T::capture_lead(1,60000)<0,
                   "capture clock validity");
    T tel;
    tel.begin(true);
    tel.record_present(S_OK,true,1,17,12,1,2,3);
    // This old edit is suppressed on the cut and has never been displayed.
    tel.record_present(S_OK,true,2,99,13,1,2,11,true);
    tel.record_present(DXGI_STATUS_OCCLUDED,true,2,98,13,1,2,10);
    auto a = tel.summarize_range(0,10);
    require_switch(a["suppressed_edits"]==1 && a["fresh_corrections"]==1 &&
                   a["source_age_samples"]==1 && a["source_to_present_p95_ms"]==20 &&
                   a["correction_age_max_ms"]==17, "suppression or timing attribution");
    tel.record_present(S_OK,true,2,18,13,1,2,4);
    tel.record_present(S_OK,true,2,34,13,1,2,4);
    const double ticks[]={.100,.110,.120,.145,.205};
    for(size_t i=0;i<5;++i) tel.presents.at(i).t_s=ticks[i];
    auto b = tel.summarize_range(0,10);
    require_switch(b["overlay_gap_samples"]==3 && b["overlay_gaps_over_25ms"]==2 &&
                   b["overlay_gaps_over_50ms"]==1, "gaps must skip occlusion");
    require_switch(tel.summarize_range(.14,.15)["overlay_gap_samples"]==0,"window boundary gap");
    require_switch(b["fresh_corrections"]==2 && b["source_age_samples"]==3,
                   "suppressed edit consumed new sequence or counted twice");
    tel.begin(true);
    tel.record_present(S_OK,false,0,11,8,1,0);
    auto c = tel.summarize_range(0,10);
    require_switch(c["source_age_samples"]==0 && c["source_to_present_p95_ms"].is_null() &&
                   c["capture_lead_p95_ms"].is_null(), "missing source timestamp fabricated");
}

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) return 2;
    try {
        if (std::wstring(argv[1])==L"--admission-only") {
            check_admission_recovery();
            return 0;
        }
        check_local_motion_control(argv[1]);
        check_sync_override(argv[1]);
        check_admission_recovery();
        check_display_controls(argv[1]);
        check_late_policy();
        check_capture_timing();
        check_pan_recovery();
        check_tray();
        check_power_reader();
        check_switches(argv[1]);
        check_double_failure(argv[1]);
        std::puts("Model switch, rollback, render parity, retry and terminal shutdown passed");
        return 0;
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "Switch regression failed: %s\n", ex.what());
        return 1;
    }
}
