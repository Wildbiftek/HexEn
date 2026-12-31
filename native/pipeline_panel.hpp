// Private implementation of OverlayControlPanel. Keep hit testing in physical
// coordinates. All layout below uses the reference's 96-DPI coordinates.
using Step = hexen::pipeline::Stage;
using Action = std::function<void()>;
bool classic_ = false, expanded_ = false;
Step selected_ = Step::Rate;
int tab_ = 0, sheet_ = 0, grid_page_ = 0;
int img_sub_ = 0, qual_sub_ = 0, sys_sub_ = 0, diag_sub_ = 0;
int logical_w_ = 790, logical_h_ = 770;
std::vector<Action> navigation_;
bool dashboard() const {
    return (hooks_.standalone || hooks_.set_renderer) && !classic_;
}
void layout_dashboard() {
    buttons_.clear();
    navigation_.clear();
    headings_.clear();
    sheet_ = 0;
    logical_w_ = hooks_.standalone ? 354 : mini_mode_ ? 270 : compact_ ? 354 : 790;
    logical_h_ = hooks_.standalone ? 415 : mini_mode_ ? 46 : compact_ ? 415 : 770;
    RECT area{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0);
    MONITORINFO mi{sizeof(mi)};
    if (hwnd_ && GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi))
        area = mi.rcWork;
    double scale = 1.;
#if _WIN32_WINNT >= 0x0A00
    scale = (hwnd_ ? GetDpiForWindow(hwnd_) : GetDpiForSystem()) / 96.;
#else
    if (auto dc = GetDC(hwnd_)) {
        scale = GetDeviceCaps(dc, LOGPIXELSX) / 96.;
        ReleaseDC(hwnd_, dc);
    }
#endif
    const int tail = !mini_mode_ && !(folded_ & 2) ? PanelStrip::tape_h : 0;
    if (area.right > area.left && area.bottom > area.top)
        scale = std::min({scale, (area.right - area.left - 12.) / logical_w_,
                          (area.bottom - area.top - 12.) / double(logical_h_ + tail)});
    panel_w_ = int(logical_w_ * scale + .5);
    panel_h_ = int(logical_h_ * scale + .5);
}
// Reuse the back buffer and logical fonts across counter and hover refreshes.
// No game frames are read here. These are GDI resources on the UI thread.
struct DashboardSurface {
    HDC dc = nullptr;
    HFONT fonts[6]{};
    HBITMAP bitmap = nullptr;
    HGDIOBJ previous = nullptr;
    HBRUSH grid = nullptr;
    int width = 0, height = 0, period = 0;
    void release() {
        if (previous)
            SelectObject(dc, previous);
        if (bitmap)
            DeleteObject(bitmap);
        if (grid)
            DeleteObject(grid);
        if (dc)
            DeleteDC(dc);
        for (auto &font : fonts) {
            if (font)
                DeleteObject(font);
            font = nullptr;
        }
        previous = nullptr;
        dc = nullptr;
        bitmap = nullptr;
        grid = nullptr;
    }
    bool prepare(HDC screen, int w, int h, int logical) {
        int step = std::max(4, MulDiv(14, w, logical));
        if (dc && w == width && h == height && step == period)
            return true;
        release();
        dc = CreateCompatibleDC(screen);
        bitmap = CreateCompatibleBitmap(screen, w, h);
        if (!dc || !bitmap) {
            release();
            return false;
        }
        previous = SelectObject(dc, bitmap);
        width = w;
        height = h;
        period = step;
        const int heights[] = {13, 14, 14, 22, 12, 24};
        for (int i = 0; i < 6; i++)
            fonts[i] =
                CreateFontW(-heights[i], 0, 0, 0, i == 2 || i == 3 || i == 5 ? 700 : 400, i == 5, 0, 0,
                            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, i == 4 ? L"Consolas" : L"Segoe UI");
        // One pattern fill replaces over a thousand individual dot commands.
        auto tile = CreateCompatibleBitmap(screen, step, step);
        if (tile) {
            SelectObject(dc, tile);
            auto old = SelectObject(dc, GetStockObject(DC_BRUSH));
            SetDCBrushColor(dc, RGB(16, 19, 22));
            PatBlt(dc, 0, 0, step, step, PATCOPY);
            SetDCBrushColor(dc, RGB(36, 42, 47));
            PatBlt(dc, 0, 0, step / 7, step / 7, PATCOPY);
            SelectObject(dc, old);
            SelectObject(dc, bitmap);
            grid = CreatePatternBrush(tile);
            DeleteObject(tile);
        }
        return true;
    }
} dashboard_surface_;
void paint_dashboard(HDC screen) {
    using K = BtnKind;
    using S = Step;
    using M = hexen::pipeline::Mode;
    using R = hexen::Rate;
    using O = hexen::Output;
    const int W = logical_w_, H = logical_h_;
    const int dragging_param =
        (drag_ >= 0 && drag_ < int(buttons_.size()) && buttons_[size_t(drag_)].kind == K::Slider)
            ? buttons_[size_t(drag_)].param
            : -1;
    const K prev_hover_kind =
        (hover_idx_ >= 0 && hover_idx_ < int(buttons_.size())) ? buttons_[size_t(hover_idx_)].kind : K::Close;
    const int prev_hover_param =
        (hover_idx_ >= 0 && hover_idx_ < int(buttons_.size())) ? buttons_[size_t(hover_idx_)].param : -1;
    buttons_.clear();
    navigation_.clear();
    if (!dashboard_surface_.prepare(screen, panel_w_, panel_h_, W))
        return;
    auto dc = dashboard_surface_.dc;
    auto &fonts = dashboard_surface_.fonts;
    int state = SaveDC(dc);
    SetMapMode(dc, MM_ANISOTROPIC);
    SetWindowExtEx(dc, W, H, nullptr);
    SetViewportExtEx(dc, panel_w_, panel_h_, nullptr);
    SetBkMode(dc, TRANSPARENT);
    const COLORREF panel = RGB(21, 23, 26), left = RGB(16, 19, 22), right = RGB(25, 28, 31),
                   card = RGB(32, 36, 42), row_bg = RGB(28, 31, 34), border = RGB(77, 87, 98),
                   subtle = RGB(52, 60, 69), white = RGB(241, 243, 246), muted = RGB(195, 205, 217),
                   dim = RGB(126, 138, 152), lime = RGB(188, 246, 113), blue = RGB(118, 196, 255),
                   purple = RGB(190, 155, 255), purple_bg = RGB(54, 38, 72),
                   amber = RGB(255, 196, 98), amber_bg = RGB(62, 44, 22),
                   green = RGB(33, 45, 30), wire = RGB(71, 83, 93);
    auto label = [&](int x, int y, int w, int h, std::string str, int font = 1,
                     COLORREF col = RGB(241, 243, 246), int align = DT_LEFT) {
        RECT r{x, y, x + w, y + h};
        SelectObject(dc, fonts[font]);
        SetTextColor(dc, col);
        DrawTextW(dc, to_wide(str).c_str(), -1, &r,
                  DT_NOPREFIX | DT_END_ELLIPSIS | DT_SINGLELINE | DT_VCENTER | align);
    };
    auto box = [&](int x, int y, int w, int h, COLORREF bg, COLORREF edge, int radius = 9) {
        fill_round(dc, {x, y, x + w, y + h}, radius, bg, edge);
    };
    auto line = [&](int x, int y, int a, int b, COLORREF c, int width = 1) {
        auto pen = CreatePen(PS_SOLID, width, c);
        auto old = SelectObject(dc, pen);
        MoveToEx(dc, x, y, nullptr);
        LineTo(dc, a, b);
        SelectObject(dc, old);
        DeleteObject(pen);
    };
    auto hit = [&](int x, int y, int w, int h, std::string name, K k, int param = 0) {
        POINT ends[] = {{x, y}, {x + w, y + h}};
        LPtoDP(dc, ends, 2);
        buttons_.push_back({{ends[0].x, ends[0].y, ends[1].x, ends[1].y}, k, param, name, {}});
        return hover_idx_ == int(buttons_.size()) - 1;
    };
    auto link = [&](int x, int y, int w, int h, std::string name, Action fn) {
        navigation_.push_back(std::move(fn));
        return hit(x, y, w, h, name, K::Navigate, int(navigation_.size()) - 1);
    };
    auto toggle = [&](int x, int y, bool on, bool enabled = true) {
        const COLORREF trk = !enabled ? subtle : on ? lime : wire;
        const COLORREF knob = !enabled ? dim : on ? left : white;
        box(x, y, 32, 18, trk, trk, 18);
        box(x + (on ? 17 : 3), y + 3, 12, 12, knob, knob, 12);
    };
    auto number = [](double v) {
        char tmp[32];
        std::snprintf(tmp, sizeof(tmp), "%.1f", v);
        return std::string(tmp);
    };
    auto number2 = [](double v) {
        char tmp[32];
        std::snprintf(tmp, sizeof(tmp), "%.2f", v);
        return std::string(tmp);
    };
    auto tel = hooks_.get_telemetry ? hooks_.get_telemetry() : PanelTelemetry{};
    capture_width_ = tel.width;
    capture_height_ = tel.height;
    const int pi = hooks_.get_preset ? hooks_.get_preset() : -1,
              fi = hooks_.get_family ? hooks_.get_family() : -1;
    const bool valid = pi >= 0 && pi < int(presets_.size());
    auto preset = valid ? presets_[pi] : LadderPreset{};
    auto focus = hooks_.get_foveation ? hooks_.get_foveation() : foveated::Settings{};
    if (dragging_param >= 5 && dragging_param <= 8)
        focus = pending_focus_;
    auto history = hooks_.get_history ? hooks_.get_history() : std::pair<int, int>{-1, 0};
    bool sync = hooks_.get_sync && hooks_.get_sync();
    bool lens = !(folded_ & 1) && hooks_.lens_feed && !mini_mode_;
    hexen::pipeline::Plan p;
    p.enabled = !hooks_.get_enabled || hooks_.get_enabled();
    p.mode = hooks_.standalone ? M::Frames : sync ? M::Sync : M::Async;
    p.rate = hooks_.effect_rate ? hooks_.effect_rate() : R::Full;
    p.automatic = hooks_.get_auto_preset && hooks_.get_auto_preset();
    p.pair = preset.is_2x;
    p.history = history.first > 0 && history.second > 0 && !preset.is_tile_ref;
    p.sampling = focus.enabled && tel.foveated_preset >= 0 && !preset.is_tile_ref;
    p.motion = hooks_.get_local_motion && hooks_.get_local_motion();
    p.midpoint = sync && hooks_.sync_frame_gen && hooks_.sync_frame_gen() &&
                 (!hooks_.can_frame_gen || hooks_.can_frame_gen());
    p.prediction = p.effective() != R::Full && hooks_.predict_effect && hooks_.predict_effect();
    p.tiles = tiles_available() && hooks_.refine_tiles();
    auto path = hexen::pipeline::resolve(p, expanded_);
    const std::string model =
        fi >= 0 && fi < int(families_.size()) ? families_[fi].short_label : tel.model_title;
    auto g1 = preset.grid, g2 = grid(preset.pass2_idx);
    if (p.sampling && p.pair) {
        auto plan = preview_pair(pi, focus, int(focus.pair));
        if (plan.active()) {
            g1 = grid(plan.first.graph);
            g2 = grid(plan.second.graph);
        }
    } else if (p.sampling && tel.foveated_preset < int(presets_.size()))
        g1 = presets_[tel.foveated_preset].grid;
    const bool super_fov = p.sampling && !p.pair && tel.foveated_preset == pi &&
                           focus.single == foveated::Single::Super640;
    auto dims = [](auto g) { return std::to_string(g.w) + " × " + std::to_string(g.h); };
    const std::string grids =
        valid ? (super_fov ? "640+ (800 eff)" : std::to_string(g1.w) + (p.pair ? " → " + std::to_string(g2.w) : ""))
              : "Waiting";
    const std::string mode = sync ? "Sync" : "Async", rate = hexen::update_label(p.effective());
    const std::string out = hooks_.active_output ? hooks_.active_output() : "Waiting";
    int split = hooks_.get_split ? hooks_.get_split() : 0;
    static constexpr const char *compare[] = {"Off", "50%", "25%", "75%", "Cursor", "Loupe"};
    const std::string summary = p.enabled ? model + " · " + grids + " · " + mode +
                                                (sync ? (p.midpoint ? " · Frame gen" : "") : " · " + rate)
                                : lens    ? "Lens preview only"
                                          : "Bypass";
    auto slider_modern = [&](int x, int y, int w, int index, int val, std::string name,
                             int neutral_val = -9999, std::string val_text = "") {
        const bool active_drag = dragging_param == index;
        const bool hot = hit(x, y + 16, w, 24, name, K::Slider, index);
        const int val_w = val_text.empty() ? 52 : 96;
        label(x, y, w - val_w, 20, name, 1, hot || active_drag ? white : RGB(224, 230, 238));
        label(x + w - val_w, y, val_w, 20, val_text.empty() ? std::to_string(val) + "%" : val_text,
              4, lime, DT_RIGHT);
        const int hi = slider_max(index, focus), lo = slider_min(index, hi);
        const int span = std::max(1, hi - lo);
        const int clamped = std::clamp(val, lo, hi);
        const int d = MulDiv(clamped - lo, w, span);
        box(x, y + 26, w, 4, wire, wire, 4);
        if (neutral_val >= lo && neutral_val <= hi) {
            const int nt = x + MulDiv(neutral_val - lo, w, span);
            line(nt, y + 22, nt, y + 34, border, 1);
        }
        if (d > 0)
            box(x, y + 26, d, 4, lime, lime, 4);
        box(x + d - 6, y + 22, 12, 12, hot || active_drag ? white : lime, left, 12);
    };
    auto open = [this](S s, int t = -1) {
        selected_ = s;
        if (t >= 0) {
            tab_ = t;
        } else {
            switch (s) {
            case S::Rate: case S::Prediction: case S::Tiles: tab_ = 0; break;
            case S::P1: case S::P2: case S::History: tab_ = 1; qual_sub_ = 0; break;
            case S::Sampling: tab_ = 1; qual_sub_ = 1; break;
            case S::Image: case S::Compare: case S::Reconstruct: tab_ = 2; break;
            case S::Model: case S::Midpoint: case S::Alignment: case S::Deadline: case S::Base: tab_ = 3; break;
            case S::Present: case S::System: tab_ = 4; sys_sub_ = 0; break;
            case S::Capture: tab_ = 4; sys_sub_ = 1; break;
            default: tab_ = 5; break;
            }
        }
        sheet_ = 0;
        if (compact_)
            toggle_compact();
    };
    // The layered HWND is rectangular, like the ticker. Initialize every
    // pixel on each pass, including the corners of a reused back buffer.
    const RECT background{0, 0, W, H};
    SetDCBrushColor(dc, panel);
    FillRect(dc, &background, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    // Frameless top-left specular shoulder accent along the HUD border where the protruding
    // emblem perches — catches the conspicuous emerald glow when Effect is ON, unlit slate when OFF!
    // Starts inset at (3, 2)/(2, 3) so the 1px outer rail and corner pixel (1, 1) stay untouched.
    {
        const auto env = hooks_.screen_env ? hooks_.screen_env->read() : ScreenSpecularEnv::Snapshot{};
        const COLORREF glow_edge = p.enabled
            ? RGB(44, 232, 122)
            : RGB(
                std::clamp(int(50 + env.top_r * 30), 0, 255),
                std::clamp(int(54 + env.top_g * 30), 0, 255),
                std::clamp(int(62 + env.top_b * 34), 0, 255));
        const COLORREF glow_soft = p.enabled
            ? RGB(20, 128, 66)
            : RGB(
                std::clamp(int(34 + env.top_r * 20), 0, 255),
                std::clamp(int(38 + env.top_g * 20), 0, 255),
                std::clamp(int(44 + env.top_b * 22), 0, 255));
        const int cw = mini_mode_ ? 52 : compact_ ? 48 : hooks_.standalone ? 72 : 114;
        const int ch = mini_mode_ ? 34 : compact_ ? 40 : hooks_.standalone ? 46 : 54;
        line(3, 2, cw, 2, glow_edge, 2);
        line(2, 3, 2, ch, glow_edge, 2);
        line(4, 4, cw - 14, 4, glow_soft, 1);
    }
    int hy = mini_mode_ ? 22 : compact_ ? 26 : 31;
    if (hooks_.standalone) {
        const bool can_warp = hooks_.can_framewarp && hooks_.can_framewarp();
        const bool use_warp = can_warp && hooks_.framewarp && hooks_.framewarp();
        label(80, 10, 104, 42, "HexEn", 5);
        label(190, 11, 66, 39, "Effect", 2);
        toggle(252, 22, p.enabled);
        hit(188, 8, 105, 44, "Effect", K::ToggleEnabled);
        label(302, 7, 43, 43, "×", 3, muted, DT_CENTER);
        hit(302, 7, 43, 43, "Close", K::Close);
        label(19, 55, can_warp ? 172 : 317, 25, "FRAME GENERATION ONLY", 4, lime);
        if (can_warp) {
            const std::string mode_lbl = use_warp ? "Framewarp · GPU" : "Interpolate";
            const bool hot = link(195, 53, 142, 24, mode_lbl, hooks_.toggle_framewarp);
            box(195, 53, 142, 24, use_warp ? green : card, hot || use_warp ? lime : border, 6);
            label(195, 53, 142, 24, mode_lbl, 4, use_warp ? lime : white, DT_CENTER);
        }
        const int step = path.count > 4 ? 38 : 48, card_h = path.count > 4 ? 32 : 40;
        for (unsigned i = 0; i < path.count; i++) {
            auto s = path.stages[i];
            std::string name = s == S::Capture    ? tel.capture_status
                               : s == S::Pair     ? (use_warp ? "Live frame" : "Source pair")
                               : s == S::Midpoint ? (use_warp ? "Motion and warp" : "Motion and midpoint")
                               : s == S::Present  ? "Presentation"
                                                  : "Paused";
            std::string detail = s == S::Capture
                                     ? std::to_string(tel.width) + " × " + std::to_string(tel.height)
                                 : s == S::Pair     ? (use_warp ? "Zero added delay" : "Two real images")
                                 : s == S::Midpoint ? tel.header_title
                                 : s == S::Present  ? (use_warp
                                                           ? (tel.hdr_active ? "DX12 · HDR" : "DX12 · SDR")
                                                           : (tel.hdr_active ? "DX11 · HDR" : "DX11 · SDR"))
                                                    : "Press Effect to resume";
            int y = 84 + step * i;
            if (i)
                line(175, y - (step - card_h) - 1, 175, y, wire, 2);
            box(17, y, 320, card_h, card, border);
            label(27, y, 164, card_h, name, 2);
            label(193, y, 134, card_h, detail, 0, muted, DT_RIGHT);
        }
        label(19, 281, 316, 23, tel.capture_detail);
        label(19, 304, 316, 23,
              number(tel.total_ms) + (use_warp ? " ms motion   ·   Zero added base latency"
                                               : " ms mean motion   ·   Midpoints add latency"),
              0, muted);
        box(17, 345, 320, 48, green, lime);
        label(17, 345, 320, 48, "Return to enhancement tray", 2, lime, DT_CENTER);
        link(17, 345, 320, 48, "Return to enhancement", hooks_.switch_player);
    } else if (mini_mode_) {
        label(58, 1, 110, 22, p.enabled ? mode + "  " + grids : "Bypass", 2);
        label(58, 21, 110, 20, number(tel.fresh_hz) + " edits/s", 4, muted);
        toggle(177, 14, p.enabled);
        hit(170, 4, 46, 38, "Effect", K::ToggleEnabled);
        label(222, 0, 42, H, "+", 3);
        hit(218, 1, 50, 44, "Expand", K::ToggleMini);
    } else {
        if (!compact_ || !hooks_.lens_feed)
            label(compact_ ? 56 : 126, hy - 18, compact_ ? 41 : 82, 36, "HexEn", compact_ ? 2 : 5);
        if (hooks_.lens_feed) {
            const int x = compact_ ? 55 : 252, w = compact_ ? 40 : 100;
            const char* name = lens ? "Fold lens" : "Open lens";
            const bool hot = hit(x, hy - 15, w, 30, name, lens ? K::HideLens : K::FoldStrip, 1);
            box(x, hy - 15, w, 30, lens ? green : card, hot || lens ? lime : border);
            label(x, hy - 15, w, 30, compact_ ? (lens ? "Fold" : "Lens") : name, 1, lens ? lime : white, DT_CENTER);
        }
        if (!compact_) {
            label(210, hy - 11, hooks_.lens_feed ? 40 : 170, 22,
                  hooks_.lens_feed || tel.arch_badge.empty() ? "R31" : "R31  ·  " + tel.arch_badge, 4, muted);
            if (lens) {
                const bool docked = lens_.docked;
                const bool hot = hit(357, hy - 15, 90, 30, "Dock lens", K::DockLens);
                box(357, hy - 15, 90, 30, docked ? card : green, hot || !docked ? lime : border);
                label(357, hy - 15, 90, 30, docked ? "Undock lens" : "Dock lens", 1,
                      hot || !docked ? lime : white, DT_CENTER);
            }
            if (parked_) {
                const bool hot = hit(452, hy - 15, 72, 30, "Raise", K::Raise);
                box(452, hy - 15, 72, 30, green, lime);
                label(452, hy - 15, 72, 30, "Raise", 2, hot ? white : lime, DT_CENTER);
            }
        }
        label(W - 252, hy - 11, 48, 22, "Effect", 2);
        toggle(W - 204, hy - 9, p.enabled);
        hit(W - 257, hy - 15, 93, 30, "Effect", K::ToggleEnabled);
        line(W - 157, hy - 10, W - 157, hy + 10, border);
        {
            const bool hot = link(W - 149, hy - 15, 31, 30, "Reset image", [this] { sheet_ = sheet_ == 5 ? 0 : 5; });
            if (hot || sheet_ == 5)
                box(W - 149, hy - 15, 31, 30, sheet_ == 5 ? green : card, sheet_ == 5 ? lime : border, 7);
            label(W - 149, hy - 15, 31, 30, "↶", 3, hot || sheet_ == 5 ? white : muted, DT_CENTER);
        }
        auto hdr_icon = [&](int x, const char *tip, const char *glyph, K k) {
            const bool hot = hit(x, hy - 15, 31, 30, tip, k);
            if (hot)
                box(x, hy - 15, 31, 30, card, border, 7);
            label(x, hy - 15, 31, 30, glyph, 3, hot ? white : muted, DT_CENTER);
        };
        hdr_icon(W - 116, "Compact", compact_ ? "□" : "▣", K::Compact);
        hdr_icon(W - 83, "Mini", "−", K::ToggleMini);
        hdr_icon(W - 50, "Close", "×", K::Close);
        std::string titles[] = {"Mode", "Model", "Quality", "Compare"};
        std::string values[] = {mode, model, p.automatic ? "Auto" : grids, compare[std::clamp(split, 0, 5)]};
        int bounds[] = {21, 196, 370, 603, 777};
        for (int i = 0; i < 4; i++) {
            int x = compact_ ? 14 + (i % 2) * 166 : bounds[i], y = compact_ ? 51 + (i / 2) * 42 : 60;
            int w = compact_ ? 161 : bounds[i + 1] - x - 8;
            bool hot = link(x, y, w, 37, titles[i], [this, i] {
                sheet_ = sheet_ == i + 1 ? 0 : i + 1;
                grid_page_ = 0;
            });
            box(x, y, w, 37, card, hot || sheet_ == i + 1 ? lime : border);
            int offset = i == 3 ? 73 : i == 2 ? 60 : 55;
            label(x + 10, y, offset - 10, 37, titles[i], 0, muted);
            label(x + offset, y, w - offset - 18, 37, values[i], 2);
            label(x + w - 17, y, 16, 37, "⌄", 1, muted);
        }
        const int strength = hooks_.get_strength ? hooks_.get_strength() : 100;
        if (compact_) {
            slider_modern(16, 164, 322, 0, strength, "Strength");
            line(16, 216, 338, 216, border);
            const bool warp = !sync && hooks_.can_framewarp && hooks_.can_framewarp();
            label(16, 219, warp ? 114 : 220, 40, "Local motion", 2);
            toggle(warp ? 132 : 306, 230, p.motion);
            hit(12, 219, warp ? 155 : 331, 40, "Local motion", K::ToggleLocalMotion);
            if (warp) {
                const bool automatic = hooks_.framewarp();
                const char* name = automatic ? "Framewarp Auto" : "Framewarp Off";
                const bool hot = link(175, 219, 168, 40, name, hooks_.toggle_framewarp);
                box(177, 222, 161, 33, automatic ? green : card, automatic || hot ? lime : border);
                label(177, 222, 161, 33, name, 2, automatic ? lime : white, DT_CENTER);
            }
            bool pipe_hot = hit(16, 263, 140, 33, "Open pipeline", K::Compact);
            box(16, 263, 140, 33, card, pipe_hot ? lime : border);
            label(16, 263, 140, 33, "Open pipeline", 2, white, DT_CENTER);
            bool hot = link(165, 263, 173, 33, "Diagnostics", [open] { open(S::Metrics, 5); });
            box(165, 263, 173, 33, card, hot ? lime : border);
            label(165, 263, 173, 33, "Diagnostics", 2, white, DT_CENTER);
        } else {
            const char *tabs[] = {"Pipeline", "Quality", "Image", "Motion", "System", "Diagnostics"};
            const S dest[] = {S::Rate, S::P1, S::Image, S::Alignment, S::System, S::Metrics};
            for (int i = 0; i < 6; i++) {
                int x = i * 130 + 5;
                bool hot = link(x, 108, 129, 41, tabs[i], [this, i, s = dest[i]] {
                    sheet_ = 0;
                    tab_ = i;
                    if (i == 1) qual_sub_ = 0;
                    if (i == 2) img_sub_ = 0;
                    if (i == 4) sys_sub_ = 0;
                    if (i == 5) diag_sub_ = 0;
                    selected_ = i ? s : (hooks_.get_sync && hooks_.get_sync() ? S::Deadline : S::Rate);
                });
                label(x, 108, 129, 41, tabs[i], tab_ == i ? 2 : 1,
                      tab_ == i ? lime
                      : hot     ? white
                                : muted,
                      DT_CENTER);
                if (tab_ == i)
                    line(x + 15, 148, x + 114, 148, lime, 2);
            }
            box(1, 150, 389, 555, left, left, 0);
            box(390, 150, 399, 555, right, right, 0);
            line(390, 150, 390, 705, border);
            if (dashboard_surface_.grid) {
                RECT bg{1, 150, 389, 705};
                SetBrushOrgEx(dc, MulDiv(9, panel_w_, W), MulDiv(158, panel_h_, H), nullptr);
                FillRect(dc, &bg, dashboard_surface_.grid);
            }
            box(15, 159, 153, 22, left, left);
            label(21, 158, 145, 24, "●  EFFECT PIPELINE", 4, lime);
            label(273, 158, 106, 24, expanded_ ? "−  Less detail" : "+  More stages", 0, muted, DT_CENTER);
            link(269, 155, 112, 31, "More stages", [this] { expanded_ = !expanded_; });
            auto node = [&](S s, int x, int y, int w, int h) {
                std::string name, sub, icon = "▤";
                COLORREF shade = blue;
                switch (s) {
                case S::Capture:
                    name = tel.is_dxgi             ? "Display capture"
                           : tel.capture_mode == 2 ? "Monitor capture"
                                                   : "Windows capture";
                    sub = (tel.is_dxgi ? "DXGI   " : "WGC   ") + std::to_string(tel.width) + " × " +
                          std::to_string(tel.height);
                    break;
                case S::Base:
                    name = "Current frame";
                    sub = "Original RGB";
                    icon = "◩";
                    break;
                case S::Rate:
                    name = "Neural rate";
                    sub = rate;
                    icon = "∿";
                    shade = lime;
                    break;
                case S::Deadline:
                    name = "NPU deadline";
                    sub = hooks_.get_deadline && hooks_.get_deadline()
                              ? std::to_string(hooks_.get_deadline()) + " Hz"
                              : "Off";
                    break;
                case S::History:
                    name = "Neural history";
                    sub = p.history ? std::to_string(history.second) + "%" : "Off";
                    break;
                case S::Sampling:
                    name = "Foveation";
                    sub = p.sampling ? "Active" : "Uniform";
                    break;
                case S::P1:
                case S::P2:
                    name = s == S::P1 ? "Pass 1" : "Pass 2";
                    sub = dims(s == S::P1 ? g1 : g2);
                    if (p.sampling && (s == S::P1 || !foveated::first_only(focus.pair)))
                        sub += "  FOV";
                    icon = "▦";
                    shade = purple;
                    break;
                case S::Alignment:
                    name = p.motion ? "Local motion" : "Alignment";
                    sub = !p.motion ? "Local off"
                        : (hooks_.get_direct_drive && hooks_.get_direct_drive() && hooks_.gpu_active && hooks_.gpu_active())
                              ? "Direct Drive"
                              : "Align edit";
                    icon = "✥";
                    break;
                case S::Prediction:
                    name = "Prediction";
                    sub = p.prediction ? "On" : "Off";
                    break;
                case S::Tiles:
                    name = "Tile refinement";
                    sub = p.tiles ? "On" : "Off";
                    shade = purple;
                    break;
                case S::Reconstruct:
                    name = "Reconstruction";
                    sub = hooks_.gpu_active && hooks_.gpu_active() ? "Hybrid GPU" : "CPU";
                    sub += tel.hdr_active ? "   HDR" : "   SDR";
                    icon = "◇";
                    shade = lime;
                    break;
                case S::Present:
                    name = "Presentation";
                    sub = out;
                    break;
                case S::Midpoint:
                    name = "Frame generation";
                    sub = "Completed pair";
                    break;
                case S::Bypass:
                    name = lens ? "Lens preview" : "Bypass";
                    sub = lens ? "Preview region only" : "Press Effect to resume";
                    break;
                default:
                    return;
                }
                bool hot = link(x, y, w, h, name, [open, s] { open(s); });
                bool active = s == selected_ || (!p.pair && s == S::P1 && selected_ == S::P2) ||
                              (s == S::Sampling && tab_ == 1 && qual_sub_ == 1) ||
                              (s == S::Capture && tab_ == 4 && sys_sub_ == 1);
                box(x, y, w, h, active ? green : card, active ? lime : hot ? muted : border, 17);
                label(x + 6, y, 27, h, icon, 3, active ? lime : shade, DT_CENTER);
                if (h < 36) {
                    if (s == S::P1 || s == S::P2 || s == S::Rate)
                        name += "   " + sub;
                    else if (sub == "Off" || sub == "On") {
                        if (s == S::Tiles) name = "Tiles";
                        name += "   " + sub;
                    }
                    label(x + 37, y, w - 42, h, name, 2, active ? lime : white);
                    return;
                }
                label(x + 38, y + 1, w - 45, h / 2, name, 2, active ? lime : white);
                label(x + 38, y + h / 2 - 1, w - 43, h / 2, sub, s == S::Present ? 0 : 4, active ? lime : muted);
            };
            if (path.fork) {
                int mid = int(path.count) - 4;
                int pitch = std::min(65, 264 / mid), nh = std::min(47, pitch - 4);
                line(195, 244, 195, 266, lime, 2);
                line(99, 266, 285, 266, wire, 2);
                line(99, 266, 99, 545, wire, 2);
                line(285, 266, 285, 545, wire, 2);
                if (selected_ == S::Rate) {
                    line(195, 266, 285, 266, lime, 2);
                    line(285, 266, 285, 279, lime, 2);
                }
                line(99, 545, 286, 545, wire, 2);
                line(195, 545, 195, 655, wire, 2);
                node(S::Capture, 94, 202, 203, 47);
                node(S::Base, 23, 320, 153, 66);
                box(57, 411, 84, 22, left, border);
                label(25, 411, 148, 22, "SOURCE", 4, muted, DT_CENTER);
                for (int i = 0; i < mid; i++) {
                    auto s = path.stages[2 + i];
                    int top = 279 + pitch * i;
                    if (expanded_ && path.has(S::Base, s, hexen::pipeline::Route::Feed::Guide)) {
                        int gy = top + nh / 2;
                        for (int x = 102; x < 197; x += 6)
                            line(x, gy, x + 3, gy, blue);
                        box(122, gy - 10, 52, 20, left, border);
                        label(122, gy - 10, 52, 20, "GUIDE", 4, blue, DT_CENTER);
                    }
                    node(s, 198, top, 175, nh);
                }
                node(S::Reconstruct, 85, 563, 221, 47);
                node(S::Present, 85, 633, 221, 47);
            } else {
                int pitch = std::min(70, 496 / int(path.count));
                line(195, 222, 195, 222 + pitch * (int(path.count) - 1), wire, 2);
                for (unsigned i = 0; i < path.count; i++)
                    node(path.stages[i], 65, 201 + pitch * i, 260, std::min(48, pitch - 6));
            }

            // ---- Right Inspector Design System Helpers ----
            auto title = [&](std::string a, std::string b, std::string c = "") {
                label(413, 166, 354, 32, a, 3);
                label(413, 200, 354, 21, b, 1, muted);
                label(413, 220, 354, 21, c, 1, muted);
            };
            auto title_sub = [&](std::string a, std::string b, std::string badge = "", COLORREF badge_col = RGB(188, 246, 113)) {
                const int tw = badge.empty() ? 354 : 264;
                label(413, 161, tw, 28, a, 3);
                if (!badge.empty()) {
                    box(683, 164, 84, 22, left, badge_col, 11);
                    label(683, 164, 84, 22, badge, 4, badge_col, DT_CENTER);
                }
                label(413, 190, 354, 19, b, 0, muted);
            };
            auto segmented = [&](int sy, const char* lbl0, const char* lbl1, int active_idx,
                                 Action fn0, Action fn1, bool dot0 = false, bool dot1 = false) {
                box(413, sy, 354, 30, left, subtle, 9);
                const int pw = 173;
                for (int si = 0; si < 2; ++si) {
                    const int px = 415 + si * 177;
                    const char* lbl = si == 0 ? lbl0 : lbl1;
                    const bool on = active_idx == si;
                    const bool hot = link(px, sy + 2, pw, 26, lbl, si == 0 ? std::move(fn0) : std::move(fn1));
                    if (on || hot)
                        box(px, sy + 2, pw, 26, on ? green : card, on ? lime : border, 7);
                    label(px, sy + 2, pw, 26, lbl, on ? 2 : 1, on ? lime : hot ? white : muted, DT_CENTER);
                    if (!on && ((si == 0 && dot0) || (si == 1 && dot1)))
                        box(px + pw - 14, sy + 12, 6, 6, lime, lime, 6);
                }
            };
            int y = 254;
            auto option = [&](std::string a, std::string b, bool on, K k, int v = 0, Action fn = {},
                              bool available = true, int h = 50) {
                bool hot = available && (fn ? link(413, y, 354, h, a, std::move(fn)) : hit(413, y, 354, h, a, k, v));
                box(413, y, 354, h, on ? green : row_bg, on ? lime : hot ? muted : border, 13);
                label(426, y + 5, 290, 20, a, 2, !available ? dim : on ? lime : white);
                label(426, y + 24, 290, 20, b, 0, !available ? dim : muted);
                label(723, y, 41, h, !available ? "—" : on ? "✓" : "›", 3, !available ? dim : on ? lime : muted, DT_CENTER);
                y += h + 5;
            };
            auto toggle_card = [&](std::string a, std::string b, bool on, K k, int v = 0, Action fn = {},
                                   bool available = true, int h = 48) {
                bool hot = available && (fn ? link(413, y, 354, h, a, std::move(fn)) : hit(413, y, 354, h, a, k, v));
                box(413, y, 354, h, on ? green : row_bg, on ? lime : hot ? muted : border, 13);
                label(426, y + 4, 282, 20, a, 2, !available ? dim : on ? lime : white);
                label(426, y + 23, 282, 20, b, 0, !available ? dim : muted);
                toggle(722, y + (h - 18) / 2, on, available);
                y += h + 5;
            };
            auto go = [&](std::string a, std::string b, S s, int h = 48) {
                option(a, b, false, K::Navigate, 0, [open, s] { open(s); }, true, h);
            };
            auto half_card = [&](int x, int cy, int w, int h, std::string a, std::string b, bool on,
                                 COLORREF acc, COLORREF acc_bg, K k, int v = 0, Action fn = {}, bool available = true) {
                const bool hot = available && (fn ? link(x, cy, w, h, a, std::move(fn)) : hit(x, cy, w, h, a, k, v));
                box(x, cy, w, h, on ? acc_bg : card, on ? acc : hot ? muted : border, 11);
                label(x + 11, cy + 4, w - 22, 20, a, 2, !available ? dim : on ? acc : white);
                label(x + 11, cy + 23, w - 22, 19, b, 0, !available ? dim : muted);
            };
            auto tiles = [&] {
                if (tiles_available())
                    toggle_card("Tile refinement", "Use V81 on uncertain motion regions", p.tiles, K::RefineTiles);
                else
                    label(414, y, 352, 32, "Tiles need a V81 motion bundle and eligible motion.", 0, muted);
            };

            switch (selected_) {
            case S::Rate:
            case S::Prediction:
            case S::Tiles:
                if (sync && selected_ == S::Tiles) {
                    title("Motion tiles", "Refine uncertain regions between finished images.");
                    tiles();
                    break;
                }
                title("Neural rate", "Choose how often Hexagon generates fresh lighting.",
                      p.rate_blocker() ? p.rate_blocker() : "Reused lighting follows the latest real image.");
                for (auto choice : {R::Full, R::Adaptive, R::AdaptiveHalf}) {
                    option(hexen::update_label(choice),
                           choice == R::Full       ? "Request edits whenever the NPU is ready"
                           : choice == R::Adaptive ? "Slow down in steady scenes"
                                                   : "Reuse lighting on alternating frames",
                           choice == p.effective(), K::Navigate, 0, [this, choice, p, open] {
                               if (p.rate_blocker() && choice != R::Full)
                                   open(p.mode == M::Sync ? S::Model
                                        : p.sampling      ? S::Sampling
                                        : p.automatic     ? S::P1
                                                          : S::Alignment);
                               else if (hooks_.set_rate)
                                   hooks_.set_rate(choice);
                           });
                }
                box(413, y + 6, 354, 78, left, subtle, 13);
                label(426, y + 13, 330, 20,
                      p.effective() == R::Adaptive ? "ADAPTIVE  ·  SCENE DEPENDENT"
                                                   : "EXAMPLE CADENCE  ·  12 CAPTURES",
                      4, muted);
                for (int i = 0; i < 12; i++)
                    box(426 + 27 * i, y + 38, 23, 16,
                        p.effective() == R::Adaptive                ? blue
                        : p.effective() == R::AdaptiveHalf && i % 2 ? wire
                                                                    : lime,
                        left, 5);
                label(426, y + 58, 330, 19,
                      p.effective() == R::Adaptive ? "Variable intervals"
                                                   : "Green   Fresh request       Grey   Reuse",
                      0, muted);
                y += 96;
                if (p.effective() != R::Full)
                    toggle_card("Prediction", "Estimate changes between fresh edits", p.prediction, K::Prediction);
                else
                    go("Motion controls", "Source alignment and frame generation", S::Alignment);
                tiles();
                break;

            case S::P1:
            case S::P2:
            case S::Sampling:
            case S::History: {
                const bool show_fov = (qual_sub_ == 1);
                if (show_fov) {
                    title_sub("Foveated sampling",
                              "Keep full neural density in the center, accelerate edges.",
                              p.sampling ? "ACTIVE" : focus.enabled ? "ARMED" : "",
                              p.sampling ? lime : amber);
                } else {
                    title_sub(selected_ == S::History        ? "Neural history"
                              : selected_ == S::P2 && p.pair ? "Pass 2"
                                                             : "Quality",
                              (p.pair ? "Pass 2 refines lighting from pass 1   ·   "
                                      : "One correction per input   ·   ") +
                                  (p.sampling && !tel.pair_grids.empty() ? tel.pair_grids : grids),
                              p.automatic ? "AUTO" : "");
                }
                segmented(214, "Grids & History", "Foveation", qual_sub_,
                          [this] { qual_sub_ = 0; if (selected_ == S::Sampling) selected_ = S::P1; },
                          [this] { qual_sub_ = 1; selected_ = S::Sampling; },
                          false, focus.enabled);
                y = 254;
                if (!show_fov) {
                    // Quick detail/speed shortcuts for Preset B when eligible
                    if (model == "Preset B" && !tel.family_switching && hooks_.set_preset &&
                        !focus.enabled && (!hooks_.can_auto_output || hooks_.can_auto_output())) {
                        int detail = -1, speed = -1;
                        for (int i = 0; i < int(presets_.size()); ++i) {
                            const auto &g = presets_[i];
                            if (g.ui_hidden || g.is_tile_ref) continue;
                            if (!g.is_2x && g.grid.w == 448) speed = i;
                            if (g.is_2x && g.grid.w == 320 && grid(g.pass2_idx).w == 384) detail = i;
                        }
                        if (speed >= 0 && detail >= 0) {
                            auto pick = [&](int x, int index, const char *name, const char *size) {
                                bool active = !p.automatic && index == pi;
                                bool hot = link(x, y, 171, 48, name, [this, index] { hooks_.set_preset(index); });
                                box(x, y, 171, 48, active ? green : card, active || hot ? lime : border, 11);
                                label(x + 11, y + 4, 146, 20, name, 2, active ? lime : white);
                                label(x + 11, y + 23, 146, 19, size, 0, muted);
                                if (active) label(x + 137, y + 5, 25, 22, "✓", 2, lime, DT_CENTER);
                            };
                            pick(413, detail, "More detail", "320 → 384  ·  2 passes");
                            pick(596, speed, "Faster updates", "448  ·  1 pass");
                            y += 55;
                        }
                    }
                    option("Processing grids", preset.label, false, K::Navigate, 0, [this] {
                        sheet_ = 3;
                        grid_page_ = 0;
                    }, true, 48);
                    toggle_card("Automatic quality", "Let the worker adapt grid to frame budget",
                                p.automatic, K::ToggleAuto, 0, {}, true, 48);
                    if (history.first >= 0 && !preset.is_tile_ref) {
                        toggle_card("Neural history", "Reuse temporal detail from the previous frame",
                                    p.history, K::InputHistory, history_toggle, {}, true, 48);
                        if (hooks_.history_lab) {
                            box(413, y, 354, 30, left, subtle, 8);
                            const char* hlbls[] = {"Mode", "Strength", "Reset"};
                            const int hparams[] = {history_toggle, history_cycle, history_reset};
                            for (int i = 0; i < 3; ++i) {
                                const int px = 415 + i * 118, pw = 114;
                                const bool hot = hit(px, y + 2, pw, 26, hlbls[i], K::InputHistory, hparams[i]);
                                box(px, y + 2, pw, 26, hot ? card : row_bg, hot ? lime : subtle, 6);
                                std::string txt = i == 0 ? (history.first ? "T" + std::to_string(history.first) : "Off")
                                                : i == 1 ? std::to_string(history.second) + "%"
                                                         : "Reset";
                                label(px, y + 2, pw, 26, txt, 1, i == 0 && history.first ? amber : white, DT_CENTER);
                            }
                            y += 37;
                        } else {
                            label(415, y, 76, 30, "History mix", 0, muted);
                            box(495, y, 272, 30, left, subtle, 8);
                            for (int i = 0; i < 4; ++i) {
                                const int mix = 25 * (i + 1);
                                const int px = 497 + i * 67, pw = 65;
                                const bool sel = history.second == mix;
                                const bool hot = hit(px, y + 2, pw, 26, std::to_string(mix) + "%", K::InputHistory, mix);
                                if (sel || hot)
                                    box(px, y + 2, pw, 26, sel ? (p.history ? green : card) : card,
                                        sel ? (p.history ? lime : blue) : border, 6);
                                label(px, y + 2, pw, 26, std::to_string(mix) + "%", sel ? 2 : 1,
                                      sel ? (p.history ? lime : white) : muted, DT_CENTER);
                            }
                            y += 38;
                        }
                    }
                    const bool async_1x = async_1x_allowed();
                    option("Foveated sampling",
                           p.sampling ? ("Active  ·  " + (tel.pair_grids.empty() ? grids : tel.pair_grids))
                           : focus.enabled ? "Armed  ·  Configure grids and geometry"
                           : (!sync && !p.pair && !async_1x) ? "Set up 2× first-pass foveation"
                                                             : "Prioritize center density and speed up edges",
                           focus.enabled, K::Navigate, 0,
                           [this] { qual_sub_ = 1; selected_ = S::Sampling; }, true, 48);
                    go("Neural rate", rate, S::Rate, 46);
                } else {
                    const bool async_1x = async_1x_allowed();
                    // ---- Native Modern Foveation Studio (Zero Classic Fallback!) ----
                    {
                        const bool hot = hit(413, y, 264, 46, "Foveated NR", K::Foveation);
                        box(413, y, 264, 46, focus.enabled ? green : row_bg,
                            focus.enabled ? lime : hot ? muted : border, 12);
                        label(425, y + 4, 198, 19, "Foveated NR", 2, focus.enabled ? lime : white);
                        label(425, y + 23, 198, 18,
                              sync ? "Sync 1× and 2× modes"
                                   : async_1x ? "Async 1× and 2× Pass 1 modes"
                                              : "Async 2× first-pass mode", 0, muted);
                        toggle(634, y + 14, focus.enabled);

                        const bool rhot = hit(683, y, 84, 46, "Reset center and views", K::ResetFocus);
                        box(683, y, 84, 46, card, rhot ? lime : border, 12);
                        label(683, y, 84, 46, "Reset", 2, rhot ? lime : white, DT_CENTER);
                        y += 54;
                    }
                    // 1x Grid row (Sync + Async 1x when enabled)
                    {
                        label(414, y, 80, 30, async_1x ? "1× Grid" : "1× Sync", 0,
                              (sync || async_1x) && !p.pair ? white : muted);
                        box(495, y, 272, 30, left, subtle, 8);
                        const char* slbls[] = {"Step", "384", "320", "640+"};
                        const char* shids[] = {"1x Step", "1x 384", "1x 320", "1x 640+"};
                        for (int i = 0; i < 4; ++i) {
                            const int px = 497 + i * 67, pw = 65;
                            const bool sel = int(focus.single) == i;
                            const bool hot = hit(px, y + 2, pw, 26, shids[i], K::SingleMode, i);
                            if (sel || hot)
                                box(px, y + 2, pw, 26, sel ? green : card, sel ? lime : border, 6);
                            label(px, y + 2, pw, 26, slbls[i], sel ? 2 : 1, sel ? lime : hot ? white : muted, DT_CENTER);
                        }
                        y += 36;
                    }
                    // 2x First Pass row (Async + Sync)
                    {
                        label(414, y, 80, 30, "2× Pass 1", 0, p.pair ? white : muted);
                        box(495, y, 272, 30, left, subtle, 8);
                        const char* p1lbls[] = {"Off", "Step", "Balanced", "Dense"};
                        const char* p1hids[] = {"1x only", "Step", "Balanced", "Dense"};
                        for (int i = 0; i < 4; ++i) {
                            const int px = 497 + i * 67, pw = 65;
                            const bool avail = pair_available(pi, focus, i);
                            const bool sel = int(focus.pair) == i;
                            const bool hot = hit(px, y + 2, pw, 26, p1hids[i], K::PairMode, i);
                            if (sel || (hot && avail))
                                box(px, y + 2, pw, 26,
                                    sel ? (avail ? green : card) : card,
                                    sel ? (avail ? lime : border) : border, 6);
                            label(px, y + 2, pw, 26, p1lbls[i], sel && avail ? 2 : 0,
                                  !avail ? dim : sel ? lime : hot ? white : muted, DT_CENTER);
                        }
                        y += 36;
                    }
                    // 2x Both Passes row (Sync only)
                    {
                        label(414, y, 80, 30, "2× Both", 0, sync && p.pair ? white : dim);
                        box(495, y, 272, 30, left, subtle, 8);
                        const char* p2lbls[] = {"Both", "Mixed", "Fast"};
                        const int p2modes[] = {4, 5, 6};
                        for (int i = 0; i < 3; ++i) {
                            const int px = 497 + i * 90, pw = 88;
                            const bool avail = pair_available(pi, focus, p2modes[i]);
                            const bool sel = int(focus.pair) == p2modes[i];
                            const bool hot = hit(px, y + 2, pw, 26, p2lbls[i], K::PairMode, p2modes[i]);
                            if (sel || (hot && avail))
                                box(px, y + 2, pw, 26,
                                    sel ? (avail ? green : card) : card,
                                    sel ? (avail ? lime : border) : border, 6);
                            label(px, y + 2, pw, 26, p2lbls[i], sel && avail ? 2 : 1,
                                  !avail ? dim : sel ? lime : hot ? white : muted, DT_CENTER);
                        }
                        y += 40;
                    }
                    // Geometry 2x2 Sliders
                    line(413, y, 767, y, subtle);
                    y += 8;
                    slider_modern(413, y, 170, 5, focus.width, "Center width", 60);
                    slider_modern(597, y, 170, 6, focus.height, "Center height", 60);
                    y += 44;
                    slider_modern(413, y, 170, 7, focus.x, "X offset", 0);
                    slider_modern(597, y, 170, 8, focus.y, "Y offset", 0);
                    y += 46;
                    // Inspection Preview & Outline
                    line(413, y, 767, y, subtle);
                    y += 8;
                    {
                        label(414, y, 80, 30, "Preview", 0, focus.enabled ? white : dim);
                        box(495, y, 272, 30, left, subtle, 8);
                        const char* prlbls[] = {"Output", "Pass 1", "Pass 2"};
                        for (int i = 0; i < 3; ++i) {
                            const int px = 497 + i * 90, pw = 88;
                            Button tmp{}; tmp.kind = K::PreviewInput; tmp.param = i;
                            const bool avail = view_available(pi, focus, tmp);
                            const bool sel = avail && focus.preview == i;
                            const bool hot = hit(px, y + 2, pw, 26, prlbls[i], K::PreviewInput, i);
                            if (sel || (hot && avail))
                                box(px, y + 2, pw, 26,
                                    sel ? (i == 2 ? amber_bg : green) : card,
                                    sel ? (i == 2 ? amber : lime) : border, 6);
                            label(px, y + 2, pw, 26, prlbls[i], sel ? 2 : 1,
                                  !avail ? dim : sel ? (i == 2 ? amber : lime) : hot ? white : muted, DT_CENTER);
                        }
                        y += 36;
                    }
                    {
                        label(414, y, 80, 30, "Outline", 0, focus.enabled ? white : dim);
                        box(495, y, 272, 30, left, subtle, 8);
                        const char* ollbls[] = {"Off", "P1", "P2", "Both"};
                        for (int i = 0; i < 4; ++i) {
                            const int px = 497 + i * 67, pw = 65;
                            Button tmp{}; tmp.kind = K::Outline; tmp.param = i;
                            const bool avail = view_available(pi, focus, tmp);
                            const bool sel = avail && focus.outline == i;
                            const bool hot = hit(px, y + 2, pw, 26, ollbls[i], K::Outline, i);
                            if (sel || (hot && avail))
                                box(px, y + 2, pw, 26,
                                    sel ? (i == 2 ? amber_bg : green) : card,
                                    sel ? (i == 2 ? amber : lime) : border, 6);
                            label(px, y + 2, pw, 26, ollbls[i], sel ? 2 : 1,
                                  !avail ? dim : sel ? (i == 2 ? amber : lime) : hot ? white : muted, DT_CENTER);
                        }
                        y += 40;
                    }
                    // Live Foveation Status Card
                    box(413, y, 354, 54, left, subtle, 11);
                    std::string fstat, fhint;
                    if (preset.is_tile_ref) {
                        fstat = "Paused  ·  Tiled still preset";
                        fhint = "Select a real-time 1× or 2× preset to enable foveation.";
                    } else if (!focus.enabled) {
                        fstat = "Uniform sampling  ·  Foveated NR off";
                        fhint = (sync || async_1x) ? "Toggle on for 1× (Step/384/320/640+) or 2× foveation."
                                                   : "Toggle on with a 2× preset & 2× Pass 1 mode in Async.";
                    } else if (p.sampling && p.pair && !tel.pair_grids.empty()) {
                        fstat = "Active  ·  " + tel.pair_grids + "   (Center " + tel.pair_center + ")";
                        fhint = "Pass 1 foveated · Right-click any slider to reset.";
                    } else if (p.sampling) {
                        fstat = "Active  ·  " + (super_fov ? std::string("640+") : grids) +
                                (tel.protected_center.empty() ? "" : "   (Center " + tel.protected_center + ")");
                        fhint = focus.preview ? "Showing packed input · Snapshots stay clean."
                              : super_fov     ? "Native 640 filter · 1.25× (+56%) effective center density."
                                              : "Center protected at full density · Edges accelerated.";
                    } else if (!sync && !p.pair && !async_1x) {
                        fstat = "Waiting for 2× preset (Async)";
                        fhint = "Async keeps Pass 2 uniform for motion · Pick a 2× preset.";
                    } else if (!sync && p.pair && !foveated::first_only(focus.pair)) {
                        fstat = "Select a 2× Pass 1 mode (Async)";
                        fhint = "Async supports Step, Balanced, or Dense on Pass 1.";
                    } else if (p.pair && focus.pair == foveated::Pair::Dense && (focus.width > 65 || focus.height > 65)) {
                        fstat = "Dense paused  ·  Center > 65%";
                        fhint = "Reduce Center width and height to 65% or less.";
                    } else if ((sync || async_1x) && !p.pair && focus.single == foveated::Single::Super640) {
                        fstat = "Uniform  ·  640+ requires 1× 640 preset";
                        fhint = "Choose 1× 640 for 800×450 effective center density.";
                    } else {
                        fstat = "Uniform  ·  No smaller compatible grid";
                        fhint = "Choose 448, 512, or 640 (or enable Effect) to check grid.";
                    }
                    label(425, y + 6, 330, 20, fstat, 2, p.sampling ? lime : white);
                    label(425, y + 27, 330, 20, fhint, 0, muted);
                }
                break;
            }

            case S::Image:
            case S::Compare:
            case S::Reconstruct: {
                auto t = hooks_.get_image ? hooks_.get_image() : overlay_extras::ImageTuning{};
                const int tone_v = hooks_.get_nr_tone ? hexen::look::clamp_tone_pct(hooks_.get_nr_tone()) : 100;
                const int struct_v = hooks_.get_nr_structure ? hexen::look::clamp_structure_pct(hooks_.get_nr_structure()) : 100;
                const int look_idx = hooks_.get_look_preset ? hooks_.get_look_preset() : 0;
                const auto wp_cur = hooks_.get_white_point ? hooks_.get_white_point() : std::pair<int, int>{1, 100};
                const bool hud_on = !hooks_.get_hud_guard || hooks_.get_hud_guard();
                const int sl_cur = hooks_.get_surface_lock ? std::clamp(hooks_.get_surface_lock(), 0, 2) : 1;
                const bool guards_custom = (wp_cur.first != 1) || !hud_on || (sl_cur != 1);

                title_sub("Image",
                          img_sub_ == 0 ? "Drag sliders live  ·  Right-click any slider to reset"
                                        : "Exposure anchor, HDR output, and surface protection",
                          img_sub_ == 0 && look_idx < 0 ? "CUSTOM" : "",
                          amber);
                segmented(214, "Tuning", "HDR & Guards", img_sub_,
                          [this] { img_sub_ = 0; },
                          [this] { img_sub_ = 1; },
                          false, guards_custom);
                y = 254;

                if (img_sub_ == 0) {
                    // Direct 3-Pill Look Preset Selector (Standard / Natural / Cinematic)
                    static constexpr const char* kLookSubs[3] = {
                        "100 / 100 · 1.35×",
                        "90 / 80 · 1.00×",
                        "80 / 50 · 1.35×"
                    };
                    for (int li = 0; li < 3; ++li) {
                        const int px = 413 + li * 120, pw = 114;
                        const bool on = (look_idx == li);
                        const char* lname = hexen::look::kPresets[size_t(li)].name;
                        const bool avail = bool(hooks_.set_look_preset) || bool(hooks_.cycle_look_preset);
                        const bool hot = avail && link(px, y, pw, 42, lname, [this, li] {
                            if (hooks_.set_look_preset) hooks_.set_look_preset(li);
                            else if (hooks_.cycle_look_preset) hooks_.cycle_look_preset();
                        });
                        box(px, y, pw, 42, on ? green : card, on ? lime : hot ? muted : border, 10);
                        label(px + 6, y + 3, pw - 12, 19, lname, 2, on ? lime : white, DT_CENTER);
                        label(px + 4, y + 21, pw - 8, 17, kLookSubs[li], 4, on ? lime : muted, DT_CENTER);
                    }
                    y += 50;
                    // 5 Core Sliders (40 px each)
                    slider_modern(413, y, 354, 0, strength, "Strength"); y += 40;
                    slider_modern(413, y, 354, 1, t.lighting, "Lighting", 100); y += 40;
                    slider_modern(413, y, 354, 2, t.color, "Color", 100); y += 40;
                    slider_modern(413, y, 354, 3, t.detail, "Detail", 100); y += 40;
                    slider_modern(413, y, 354, 4, t.highlights, "Highlight guard"); y += 42;
                    // Neural Conditioning 2-Up Sliders (Local Tone & Local Structure)
                    line(413, y, 767, y, subtle);
                    y += 7;
                    slider_modern(413, y, 170, 10, tone_v, "Local Tone", 100);
                    slider_modern(597, y, 170, 11, struct_v, "Local Structure", 100);
                    y += 45;
                    // Boost & Upscaler 2-Up Cards
                    const bool nat_on = hooks_.get_native && hooks_.get_native();
                    half_card(413, y, 171, 46,
                              "Boost  ·  " + number2(hooks_.get_boost ? hooks_.get_boost() : 1.0) + "×",
                              "Click to cycle gain", false, lime, green, K::CycleBoost);
                    half_card(596, y, 171, 46,
                              nat_on ? "RGB-JBU  ·  On" : "Bilinear  ·  Fast",
                              nat_on ? "Native GPU & CPU" : "Bilinear upscaler",
                              nat_on, lime, green, K::ToggleNative);
                    y += 54;
                    // Store A / Swap A-B / Reset 3-Up Action Strip
                    auto strip_btn = [&](int x, int w, std::string lbl, K k, bool accent_on, bool avail = true) {
                        const bool hot = hit(x, y, w, 32, lbl, k) && avail;
                        box(x, y, w, 32, accent_on ? green : card, accent_on ? lime : hot ? muted : border, 9);
                        label(x, y, w, 32, lbl, accent_on ? 2 : 1,
                              !avail ? dim : accent_on ? lime : white, DT_CENTER);
                    };
                    strip_btn(413, 114, have_stored_image_ ? "Store A  ✓" : "Store A", K::StoreImage, have_stored_image_);
                    strip_btn(533, 114, "Swap A / B", K::RestoreImage, false, have_stored_image_);
                    strip_btn(653, 114, "Reset tuning", K::ResetImage, false);
                } else {
                    // ---- Native Modern HDR, White Point & Guards Sub-View ----
                    const int hm = hooks_.get_hdr_mode ? std::clamp(hooks_.get_hdr_mode(), 0, 2) : 0;
                    const bool hdr_avail = !hooks_.can_hdr || hooks_.can_hdr();
                    std::string hdr_title = !hdr_avail ? "HDR   ·   Unavailable"
                                          : hm == 1    ? "HDR   ·   On (16-bit scRGB)"
                                          : hm == 2    ? "HDR   ·   Off (SDR BGRA8)"
                                                       : (tel.hdr_active ? "HDR   ·   Auto (Active)" : "HDR   ·   Auto (SDR)");
                    std::string hdr_sub = std::string(tel.os_hdr_enabled ? "Windows HDR ON" : "Windows HDR OFF") +
                                          "  ·  " + std::to_string(tel.sdr_white_nits) + " nits  ·  Ctrl+Alt+R";
                    option(hdr_title, hdr_sub, hdr_avail && (hm == 1 || (hm == 0 && tel.hdr_active)),
                           K::CycleHdr, 0, {}, hdr_avail, 50);

                    std::string wp_title;
                    if (wp_cur.first == 1) {
                        const int milli = (tel.effective_white_point_milli >= 700 && tel.effective_white_point_milli <= 1500)
                                              ? tel.effective_white_point_milli
                                              : tel.effective_white_point_pct * 10;
                        wp_title = "White point  ·  Auto (" + std::to_string(milli / 10) + "." +
                                   std::to_string(milli % 10) + "%)";
                    } else if (wp_cur.first == 2) {
                        wp_title = "White point  ·  Manual (" + std::to_string(wp_cur.second) + "%)";
                    } else {
                        wp_title = "White point  ·  Off (100% SDR)";
                    }
                    option(wp_title, "Unified bright-area exposure anchor  ·  Click to cycle",
                           wp_cur.first != 0, K::CycleWhitePoint, 0, {}, bool(hooks_.cycle_white_point), 50);

                    const int wp_disp = (wp_cur.first == 1)
                                            ? std::clamp(tel.effective_white_point_pct, 75, 135)
                                            : std::clamp(wp_cur.second, 75, 135);
                    slider_modern(413, y + 2, 354, 9, wp_disp, "Paper white", 100,
                                  std::to_string(wp_disp) + (wp_cur.first == 1 ? "% Auto" : "%"));
                    y += 48;

                    toggle_card("HUD Guard", "Protect bright UI text while keeping clouds & sky lit",
                                hud_on, K::ToggleHudGuard, 0, {}, bool(hooks_.set_hud_guard), 50);

                    static constexpr const char* kSlName[3] = {"Off", "Balanced", "Strict"};
                    option(std::string("Surface lock  ·  ") + kSlName[sl_cur],
                           "Anti-detachment edge and chroma lock in Async",
                           sl_cur != 0, K::CycleSurfaceLock, 0, {}, bool(hooks_.cycle_surface_lock), 50);

                    toggle_card("Native reconstruction", "RGB-JBU guidance · Required for DX12 & Vulkan",
                                hooks_.get_native && hooks_.get_native(), K::ToggleNative, 0, {}, true, 50);

                    // Summary status pill
                    box(413, y + 4, 354, 46, left, subtle, 11);
                    label(425, y + 9, 330, 18,
                          tel.hdr_active ? "Pipeline  ·  16-bit scRGB HDR active"
                                         : "Pipeline  ·  8-bit SDR BGRA8 active",
                          2, tel.hdr_active ? blue : white);
                    label(425, y + 27, 330, 18,
                          "Dragging Paper white switches White point to Manual.", 0, muted);
                }
                break;
            }

            case S::Model:
            case S::Midpoint:
            case S::Alignment:
            case S::Deadline:
                title("Motion",
                      sync ? "Sync processes a complete image before presenting."
                           : "Async aligns the latest edit to the current frame.",
                      sync ? "Frame generation adds latency and may skip midpoints."
                           : "Reduced rates reuse edits on real frames.");
                option(sync ? "Sync" : "Async", "Click to switch timing", true, K::ToggleSync);
                if (sync) {
                    const bool allowed = !hooks_.can_frame_gen || hooks_.can_frame_gen();
                    if (allowed)
                        toggle_card("Frame generation", "Insert a midpoint between finished images", p.midpoint,
                                    K::FrameGen);
                    else
                        go("Midpoints unavailable", "Needs a waitable two-slot queue", S::System);
                    int hz = hooks_.get_deadline ? hooks_.get_deadline() : 0;
                    toggle_card("NPU deadline", hz ? std::to_string(hz) + " Hz target" : "Off  ·  Burst mode",
                                hz != 0, K::ToggleDeadline);
                    if (hz)
                        option("Deadline rate", std::to_string(hz) + " Hz  ·  Click to cycle target",
                               false, K::DeadlineRate);
                    if (p.midpoint)
                        tiles();
                } else {
                    if (hooks_.get_direct_drive && hooks_.set_direct_drive) {
                        const bool dd_on = hooks_.get_direct_drive();
                        const bool gpu_on = !hooks_.gpu_active || hooks_.gpu_active();
                        half_card(413, y, 171, 48,
                                  "Local motion",
                                  p.motion ? "On  ·  Aligns edits" : "Off  ·  Global only",
                                  p.motion, lime, green, K::ToggleLocalMotion);
                        half_card(596, y, 171, 48,
                                  "Direct Drive",
                                  !p.motion ? "Needs Local motion"
                                  : !gpu_on ? "Needs DX12 / Vulkan"
                                  : dd_on   ? "On  ·  GPU short-step"
                                            : "Off  ·  CPU fallback",
                                  dd_on && p.motion && gpu_on, lime, green, K::ToggleDirectDrive);
                        y += 53;
                    } else {
                        toggle_card("Local motion", "Track lighting against the latest source", p.motion,
                                    K::ToggleLocalMotion);
                    }
                    if (hooks_.can_framewarp && hooks_.can_framewarp()) {
                        const bool enabled = hooks_.framewarp();
                        toggle_card(enabled ? "Framewarp   ·   Auto" : "Framewarp   ·   Off",
                                    enabled ? hooks_.framewarp_status() : "Fill spare refreshes on steady pans",
                                    enabled, K::Navigate, 0, hooks_.toggle_framewarp);
                    }
                    if (hooks_.camera_fov && hooks_.cycle_camera) {
                        auto d = hooks_.camera_fov();
                        const bool ready = hooks_.gpu_active && hooks_.gpu_active() && p.motion;
                        option("Camera rotation   ·   Preview",
                               !ready ? "Needs Hybrid GPU and Local motion"
                               : d    ? std::to_string(d) + "° horizontal   ·   Click to cycle"
                                      : "Off   ·   Set horizontal field of view",
                               ready && d, K::Navigate, 0, [this, ready, d] {
                                   if (ready || d)
                                       hooks_.cycle_camera();
                               });
                    }
                    go("Neural rate", rate, S::Rate);
                    const int sl_m = hooks_.get_surface_lock ? std::clamp(hooks_.get_surface_lock(), 0, 2) : 1;
                    static constexpr const char* kSlShort[3] = {"Off", "Balanced", "Strict"};
                    option("Surface lock", std::string(kSlShort[sl_m]) + "  ·  Click to cycle attachment",
                           sl_m != 0, K::CycleSurfaceLock);
                    toggle_card("Stall-aware refresh", "Update during missed corrections",
                                hooks_.get_stall && hooks_.get_stall(), K::StallRefresh);
                }
                if (hooks_.switch_player)
                    option("Frame generation only", "Switch player without neural lighting", false,
                           K::Navigate, 0, [this] { sheet_ = 6; });
                break;

            case S::Base:
                title("Current frame", "Original RGB stays on the fast path.",
                      "The guide helps align lighting from the last edit.");
                go("Capture", tel.capture_status, S::Capture);
                go("Alignment", p.motion ? "Local motion" : "Local motion off", S::Alignment);
                go("Reconstruction", out, S::Reconstruct);
                break;

            case S::Present:
            case S::System:
            case S::Capture: {
                const auto req = hooks_.output ? hooks_.output() : O::Auto;
                const bool show_cap = (sys_sub_ == 1);
                if (show_cap) {
                    title_sub("Capture & timing",
                              tel.capture_status.empty() ? "Capture source and WGC pacing policy" : tel.capture_status,
                              tel.capture_denied ? "DENIED" : "",
                              amber);
                } else {
                    title_sub("Graphics backend",
                              "Active  ·  " + out,
                              hexen::output_name(req));
                }
                segmented(214, "Backend", "Capture & Timing", sys_sub_,
                          [this] { sys_sub_ = 0; if (selected_ == S::Capture) selected_ = S::System; },
                          [this] { sys_sub_ = 1; selected_ = S::Capture; },
                          false, tel.capture_denied);
                y = 254;
                if (!show_cap) {
                    for (auto renderer : {O::Auto, O::Dx12, O::Vulkan, O::Compatible}) {
                        const bool vk_ok = !hooks_.can_vulkan || hooks_.can_vulkan();
                        bool ok =
                            renderer == O::Compatible ? true
                            : renderer == O::Vulkan   ? (vk_ok && (!hooks_.can_auto_output || hooks_.can_auto_output()))
                                                      : (!hooks_.can_auto_output || hooks_.can_auto_output());
                        option(hexen::output_name(renderer),
                               renderer == O::Vulkan && !vk_ok ? "Requires Vulkan 1.4 driver"
                               : !ok                           ? "Requires X2, a qualified driver and FP16"
                               : renderer == O::Auto           ? "Recommended  ·  DX12 Overlap & Matched Sync"
                               : renderer == O::Dx12           ? "Overlap & Matched Sync  ·  HDR / SDR window"
                               : renderer == O::Vulkan         ? "Apex 1.4  ·  Async + Matched Sync  ·  ION"
                                                               : "CPU reconstruction  ·  Padded DX11",
                               req == renderer, K::Navigate, 0, [this, renderer] {
                                   hooks_.set_renderer(renderer);
                               }, ok && bool(hooks_.set_renderer), 48);
                    }
                    const bool need_lock =
                        (req != O::Compatible) && hooks_.needs_window_lock && hooks_.needs_window_lock();
                    if (need_lock && hooks_.lock_game_window) {
                        const bool hot = link(413, y, 354, 44, "Lock game window", hooks_.lock_game_window);
                        box(413, y, 354, 44, green, hot ? white : lime, 12);
                        label(426, y + 4, 290, 18, "Lock game window", 2, lime);
                        label(426, y + 22, 290, 18,
                              req == O::Vulkan ? "Monitor capture blocks Vulkan  ·  Click or Ctrl+Alt+F6"
                                               : "Monitor capture blocks DX12  ·  Click or Ctrl+Alt+F6",
                              0, muted);
                        label(723, y, 41, 44, "›", 3, lime, DT_CENTER);
                        y += 50;
                    } else {
                        std::string reason = hooks_.renderer_reason ? hooks_.renderer_reason() : "";
                        box(413, y, 354, 44, left, subtle, 10);
                        RECT explanation{423, y + 5, 757, y + 40};
                        SelectObject(dc, fonts[0]);
                        SetTextColor(dc, muted);
                        DrawTextW(
                            dc,
                            to_wide(reason.empty()
                                        ? (req == O::Vulkan
                                               ? "Vulkan 1.4 Apex uses on-chip GMEM, Direct WGC, and Zero-Copy ION."
                                               : "Overlap starts Hexagon work while DX12 waits for a free slot.")
                                        : reason).c_str(),
                            -1, &explanation, DT_WORDBREAK | DT_NOPREFIX);
                        y += 50;
                    }
                    toggle_card("Share CPU", "Reduce pressure on emulated games",
                                hooks_.get_share_cpu && hooks_.get_share_cpu(), K::ShareCpu, 0, {}, true, 46);
                    toggle_card("Lens",
                                lens ? "Preview active  ·  Click to resize or fold"
                                     : "Open glass preview and pause full effect",
                                lens, K::FoldStrip, 1, {}, true, 46);
                    option("Capture & window timing",
                           tel.capture_detail.empty() ? "Source selection, WGC interval, and pacing" : tel.capture_detail,
                           false, K::Navigate, 0, [this] { sys_sub_ = 1; selected_ = S::Capture; }, true, 46);
                } else {
                    // ---- Native Modern Capture & Window Timing Sub-View ----
                    {
                        box(413, y, 270, 32, left, subtle, 9);
                        const char* clbls[] = {"Auto", "WGC", "DXGI"};
                        const HexEnTray::Action cacts[] = {
                            HexEnTray::AutoCapture, HexEnTray::WindowsCapture, HexEnTray::Duplication};
                        for (int i = 0; i < 3; ++i) {
                            const int px = 415 + i * 89, pw = 87;
                            const bool sel = tel.capture_mode == i;
                            const bool hot = hit(px, y + 2, pw, 28, clbls[i], K::CaptureAction, int(cacts[i]));
                            if (sel || hot)
                                box(px, y + 2, pw, 28, sel ? green : card, sel ? lime : border, 7);
                            label(px, y + 2, pw, 28, clbls[i], sel ? 2 : 1, sel ? lime : hot ? white : muted, DT_CENTER);
                        }
                        const bool rhot = hit(689, y, 78, 32, "Retry capture", K::CaptureAction, int(HexEnTray::Retry));
                        box(689, y, 78, 32, card, rhot ? lime : border, 9);
                        label(689, y, 78, 32, "Retry", 2, rhot ? lime : white, DT_CENTER);
                        y += 40;
                    }
                    half_card(413, y, 171, 46, "Lock game", "Focus target in 3 seconds",
                              false, lime, green, K::CaptureAction, int(HexEnTray::LockGame));
                    half_card(596, y, 171, 46, "Whole display", "Compatible monitor path",
                              false, lime, green, K::CaptureAction, int(HexEnTray::Monitor));
                    y += 54;
                    // Window Timing (WGC Interval Policy) 5-Pill Selector
                    label(414, y, 352, 18, "WINDOW TIMING  ·  WGC UPDATE INTERVAL", 4, muted);
                    y += 20;
                    {
                        box(413, y, 354, 30, left, subtle, 8);
                        const char* ivlbls[] = {"System", "Async", "Always", "Adapt", "Eco"};
                        const char* ivhids[] = {"System", "Async only", "Always", "Adaptive", "Eco"};
                        const int ivw[] = {68, 68, 70, 70, 66};
                        int px = 415;
                        for (int i = 0; i < 5; ++i) {
                            const bool sel = tel.wgc_policy == i;
                            const bool hot = hit(px, y + 2, ivw[i], 26, ivhids[i], K::WindowInterval, i);
                            if (sel || hot)
                                box(px, y + 2, ivw[i], 26, sel ? green : card, sel ? lime : border, 6);
                            label(px, y + 2, ivw[i], 26, ivlbls[i], sel ? 2 : 0, sel ? lime : hot ? white : muted, DT_CENTER);
                            px += ivw[i] + 2;
                        }
                        y += 34;
                        static constexpr const char* kTimingDesc[5] = {
                            "System uses the default Windows update interval.",
                            "Async requests 1 ms updates; Sync uses system timing.",
                            "Both Sync and Async request 1 ms minimum interval.",
                            "Adaptive limits high update rates while on battery.",
                            "Eco limits high update rates on both AC and battery."
                        };
                        const int shown_iv = (prev_hover_kind == K::WindowInterval && prev_hover_param >= 0 && prev_hover_param <= 4)
                                                 ? prev_hover_param
                                                 : std::clamp(tel.wgc_policy, 0, 4);
                        label(415, y, 350, 18, kTimingDesc[shown_iv], 0, blue);
                        y += 26;
                    }
                    if (hooks_.get_stall && hooks_.set_stall) {
                        const bool stall_on = hooks_.get_stall();
                        const bool stall_paused = sync || preset.is_tile_ref || tel.is_dxgi ||
                                                  tel.capture_mode == 2 || (hooks_.gpu_active && hooks_.gpu_active());
                        toggle_card("Stall-aware refresh",
                                    stall_on && stall_paused ? "Paused on current GPU / Sync route"
                                                             : "Refresh lighting during slow capture stalls",
                                    stall_on, K::StallRefresh, 0, {}, true, 48);
                    }
                    if (hooks_.get_cooperation && hooks_.cycle_cooperation) {
                        const int cmode = std::clamp(hooks_.get_cooperation(), 0, 5);
                        const bool cact = cmode == 5 || (cmode && hooks_.cooperation_active && hooks_.cooperation_active());
                        static constexpr const char* kCoopNames[6] = {"Off", "Observe", "Limit", "Adaptive", "Align", "Local"};
                        option(std::string("DX12 cooperation   ·   ") + kCoopNames[cmode],
                               !cmode       ? "Optional ReShade add-on  ·  Click to cycle"
                               : cmode == 5 ? "Async Overlap  ·  No add-on needed"
                               : !cact      ? "Waiting for active game and add-on"
                                            : "Connected  ·  Coordinating game submissions",
                               cact, K::Navigate, 0, hooks_.cycle_cooperation, true, 48);
                    }
                    // Live Capture Diagnostics Box
                    box(413, y + 4, 354, 90, left, subtle, 11);
                    static constexpr const char* kCapModes[3] = {"Auto", "WGC", "DXGI"};
                    label(425, y + 10, 330, 19,
                          std::string("Requested ") + kCapModes[std::clamp(tel.capture_mode, 0, 2)] +
                              (tel.capture_target.empty() ? "" : "   ·   " + tel.capture_target),
                          0, muted);
                    label(425, y + 30, 330, 19,
                          tel.capture_detail.empty() ? "Waiting for live capture stream" : tel.capture_detail,
                          1, white);
                    std::string route_line = out;
                    if (p.enabled && tel.fresh_hz > 0.0)
                        route_line += "   ·   " + number(tel.fresh_hz) + " fresh/s";
                    label(425, y + 50, 330, 19, route_line, 0, lime);
                    label(425, y + 69, 330, 18,
                          tel.capture_error.empty() ? "No capture errors" : "Error: " + tel.capture_error,
                          0, tel.capture_error.empty() ? muted : amber);
                }
                break;
            }

            default: {
                const int xm = hooks_.get_xray ? std::clamp(hooks_.get_xray(), 0, 2) : 0;
                const bool show_insp = (diag_sub_ == 1);
                title_sub(show_insp ? "Inspection" : "Diagnostics",
                          show_insp ? "Neural X-Ray, lossless snapshots, and history confidence"
                                    : (tel.capture_status.empty() ? "Live Hexagon V81 & SoC telemetry" : tel.capture_status),
                          xm == 1 ? "DELTA 4×" : xm == 2 ? "HEATMAP" : "",
                          xm == 1 ? purple : amber);
                segmented(214, "Overview", "Inspection", diag_sub_,
                          [this] { diag_sub_ = 0; },
                          [this] { diag_sub_ = 1; },
                          false, xm > 0);
                y = 254;
                if (!show_insp) {
                    // 2-Column Compact Telemetry Grid (10 live readings)
                    box(413, y, 354, 160, left, subtle, 12);
                    line(590, y + 12, 590, y + 148, subtle);
                    auto metric = [&](int col, int row, const char* lbl, std::string val, COLORREF vc) {
                        const int mx = col == 0 ? 425 : 600;
                        const int my = y + 8 + row * 29;
                        label(mx, my, 82, 24, lbl, 0, muted);
                        label(mx + 78, my, 79, 24, std::move(val), 4, vc, DT_RIGHT);
                        if (row < 4) line(mx, my + 27, mx + 157, my + 27, RGB(30, 36, 42));
                    };
                    std::string supply = tel.ac < 0 ? "Power" : tel.ac ? "AC" : "Bat";
                    if (tel.battery >= 0) supply += " " + std::to_string(tel.battery) + "%";
                    if (tel.thermal_state == 1) supply += " Warm";
                    else if (tel.thermal_state >= 2) supply += " Hot";
                    const std::string eff_str =
                        (tel.npu_watts >= 0.05 && tel.sustained_tops > 0.05)
                            ? number2(tel.sustained_tops / tel.npu_watts) + " T/W"
                            : "--";
                    const std::string mj_str =
                        (p.enabled && tel.soc_watts > 0.0 && tel.fresh_hz > 0.0)
                            ? number(1000.0 * tel.soc_watts / tel.fresh_hz) + " mJ"
                            : "--";
                    metric(0, 0, "NPU time", number(tel.npu_ms) + " ms", lime);
                    metric(1, 0, "NPU rate", number(tel.npu_hz) + " Hz", white);
                    metric(0, 1, "Fresh /s", number(tel.fresh_hz) + " /s", lime);
                    metric(1, 1, "Skipped", number(tel.suppressed_pct) + "%", blue);
                    metric(0, 2, tel.hwinfo_sources & 1 ? "NPU*" : "NPU pwr",
                           tel.npu_watts < 0 ? "--" : number2(tel.npu_watts) + " W", lime);
                    metric(1, 2, tel.hwinfo_sources & 2 ? "SoC*" : "SoC pwr",
                           tel.soc_watts < 0 ? "--" : number(tel.soc_watts) + " W", lime);
                    metric(0, 3, "Compute", tel.active_tops > 0.05 ? number(tel.active_tops) + " T" : "--", white);
                    metric(1, 3, "Eff.", eff_str, lime);
                    metric(0, 4, "Energy", mj_str, blue);
                    metric(1, 4, "Supply", supply, tel.thermal_state >= 2 ? amber : white);
                    y += 168;

                    if (!tel.calibrated_objective.empty() || !tel.calibrated_fallback_reason.empty()) {
                        const std::string cal_val = !tel.calibrated_objective.empty()
                            ? (tel.calibrated_fallback_reason.empty() || tel.calibrated_fallback_reason == "none"
                                   ? tel.calibrated_objective
                                   : tel.calibrated_objective + " · " + tel.calibrated_fallback_reason)
                            : tel.calibrated_fallback_reason;
                        box(413, y, 354, 28, left, subtle, 8);
                        label(425, y, 92, 28, "Calibration", 0, muted);
                        label(518, y, 237, 28, cal_val, 4, lime, DT_RIGHT);
                        y += 35;
                    }
                    // Quick Inspection 2-Up Cards (X-Ray & Snap PNG)
                    static constexpr const char* kXName[3] = {"X-Ray  ·  Off", "X-Ray  ·  Delta", "X-Ray  ·  Heat"};
                    half_card(413, y, 171, 48, kXName[xm], "Ctrl+Alt+D  ·  Cycle",
                              xm > 0, xm == 1 ? purple : amber, xm == 1 ? purple_bg : amber_bg, K::CycleXray);
                    half_card(596, y, 171, 48, "Snap PNG", "Before / After / Split",
                              false, blue, green, K::SnapPng);
                    y += 56;
                    toggle_card("Ticker", "Scrolling usage tips and live counters",
                                !(folded_ & 2), K::FoldStrip, 2, {}, true, 48);
                    toggle_card("Pin app",
                                tel.current_app_exe.empty() ? "Focus a game to pin its profile" : tel.current_app_exe,
                                tel.current_app_pinned, K::PinApp, 0, {}, !tel.current_app_exe.empty(), 48);
                    // Source & Route Pill
                    box(413, y + 2, 354, 34, left, subtle, 10);
                    std::string rt = tel.is_dxgi ? "DXGI" : "WGC";
                    if (!tel.arch_badge.empty()) rt += " · " + tel.arch_badge;
                    if (tel.zero_copy_ion) rt += " · ION";
                    label(425, y + 2, 165, 34,
                          "Source  " + std::to_string(tel.width) + " × " + std::to_string(tel.height), 4, muted);
                    label(592, y + 2, 163, 34, rt, 4, white, DT_RIGHT);
                } else {
                    // ---- Native Modern Inspection & History Confidence Map Sub-View ----
                    label(414, y, 352, 18, "NEURAL X-RAY  ·  CTRL+ALT+D", 4, muted);
                    y += 20;
                    {
                        box(413, y, 354, 34, left, subtle, 9);
                        const char* xlbls[] = {"Off", "Delta 4×", "AO / Bounce Heat"};
                        const char* xhids[] = {"X-Ray Off", "X-Ray Delta", "X-Ray Heatmap"};
                        const int xw[] = {84, 118, 144};
                        int px = 415;
                        for (int i = 0; i < 3; ++i) {
                            const bool sel = xm == i;
                            const bool hot = link(px, y + 2, xw[i], 30, xhids[i], [this, i] {
                                if (hooks_.set_xray) hooks_.set_xray(i);
                                else if (hooks_.cycle_xray) hooks_.cycle_xray();
                            });
                            if (sel || hot) {
                                const COLORREF fbg = sel ? (i == 1 ? purple_bg : i == 2 ? amber_bg : green) : card;
                                const COLORREF fbd = sel ? (i == 1 ? purple : i == 2 ? amber : lime) : border;
                                box(px, y + 2, xw[i], 30, fbg, fbd, 7);
                            }
                            label(px, y + 2, xw[i], 30, xlbls[i], sel ? 2 : 1,
                                  sel ? (i == 1 ? purple : i == 2 ? amber : lime) : hot ? white : muted, DT_CENTER);
                            px += xw[i] + 2;
                        }
                        y += 44;
                    }
                    option("Capture matched PNG trio", "Saves Before / After / Split PNG  ·  Ctrl+Alt+P",
                           false, K::SnapPng, 0, {}, bool(hooks_.trigger_snapshot), 48);
                    y += 4;
                    // Live 48x24 Neural History Confidence Heatmap
                    box(413, y, 354, 146, left, subtle, 12);
                    label(425, y + 7, 330, 18, "INPUT HISTORY CONFIDENCE MAP", 4, p.history ? lime : muted);
                    const auto hmap = (p.history && hooks_.history_map) ? hooks_.history_map() : std::vector<float>{};
                    if (hmap.size() == 48 * 24) {
                        for (int j = 0; j < 24; ++j) {
                            for (int i = 0; i < 48; ++i) {
                                const float v = hmap[size_t(j) * 48 + i];
                                const RECT cell_rc{425 + i * 5, y + 32 + j * 4, 425 + (i + 1) * 5, y + 32 + (j + 1) * 4};
                                SetDCBrushColor(dc, v <= 0.0f ? RGB(106, 46, 52)
                                                              : RGB(30, 74 + int(172 * v), 90 + int(112 * v)));
                                FillRect(dc, &cell_rc, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
                            }
                        }
                        label(673, y + 38, 86, 20, "● High conf", 0, RGB(70, 245, 198));
                        label(673, y + 66, 86, 20, "● Low conf", 0, RGB(107, 166, 197));
                        label(673, y + 94, 86, 20, "● Rejected", 0, RGB(252, 156, 146));
                    } else {
                        label(425, y + 54, 330, 22,
                              preset.is_tile_ref ? "History map needs a real-time preset"
                              : p.history        ? "Waiting for live neural history frame..."
                                                 : "Enable Neural History in Quality to inspect",
                              1, muted, DT_CENTER);
                        if (!p.history && !preset.is_tile_ref) {
                            const bool qhot = link(505, y + 88, 170, 30, "Open Quality",
                                                   [open] { open(S::History, 1); });
                            box(505, y + 88, 170, 30, card, qhot ? lime : border, 8);
                            label(505, y + 88, 170, 30, "Open Quality  ›", 1, qhot ? lime : white, DT_CENTER);
                        }
                    }
                    y += 156;
                    // Extended Hardware & Thermal Summary Card
                    box(413, y, 354, 114, left, subtle, 12);
                    auto info_row = [&](int r, const char* k_lbl, std::string val, COLORREF vc = RGB(241, 243, 246)) {
                        const int ry = y + 8 + r * 24;
                        label(425, ry, 68, 22, k_lbl, 0, muted);
                        label(495, ry, 260, 22, std::move(val), 4, vc, DT_RIGHT);
                    };
                    info_row(0, "Display",
                             std::to_string(tel.width) + "×" + std::to_string(tel.height) +
                                 (tel.hdr_active ? " · HDR16" : " · SDR8") + " · " +
                                 std::to_string(tel.sdr_white_nits) + " nits",
                             tel.hdr_active ? blue : white);
                    info_row(1, "Backend", out, lime);
                    std::string therm = tel.thermal_state == 0 ? "Cool"
                                      : tel.thermal_state == 1 ? "Warm"
                                      : tel.thermal_stride_active ? "Hot (1/2 Sync)"
                                      : tel.thermal_sync_mode     ? "Hot (Sync)"
                                                                  : "Hot (45 Hz cap)";
                    if (tel.ac >= 0) therm += tel.ac ? " · AC" : " · Battery";
                    if (tel.battery >= 0) therm += " " + std::to_string(tel.battery) + "%";
                    info_row(2, "Thermal", therm, tel.thermal_state >= 2 ? amber : white);
                    info_row(3, "Capture", tel.capture_status.empty() ? tel.capture_detail : tel.capture_status, muted);
                }
                break;
            }
            }
        }
        int footer = compact_ ? 303 : 705;
        line(1, footer, W - 1, footer, border);
        label(20, footer + 9, compact_ ? 319 : 470, 21, summary, 2);
        label(20, footer + 31, compact_ ? 319 : 470, 20, tel.toast_text.empty() ? out : tel.toast_text, 0,
              muted);
        const char *stats[] = {"NPU ms", "FRESH /s", "SUBMIT /s"};
        double data[] = {tel.npu_ms, tel.fresh_hz, tel.fps};
        for (int i = 0; i < 3; i++) {
            int x = (compact_ ? 46 : 486) + i * 96, y = footer + (compact_ ? 57 : 9);
            label(x, y, 92, 19, stats[i], 4, muted, DT_RIGHT);
            label(x, y + 18, 92, 23, number(data[i]), 2, white, DT_RIGHT);
        }
        if (sheet_) {
            // Modal menus own the panel's hit targets until dismissed.
            buttons_.clear();
            navigation_.clear();

            int x = compact_ ? 14 : sheet_ == 1 ? 21 : sheet_ == 2 ? 196 : sheet_ == 3 ? 370 : 433;
            int y = compact_ ? 135 : 102, w = compact_ ? 326 : 340;
            int limit = compact_ ? 5 : 12;
            struct SheetItem {
                std::string name;
                Action fn;
                bool active = false;
            };
            std::vector<SheetItem> items;
            auto item = [&](std::string name, Action fn, bool active = false) {
                items.push_back({std::move(name), std::move(fn), active});
            };
            if (sheet_ == 1) {
                item(
                    "Async   ·   Latest frame",
                    [this] {
                        if (hooks_.set_sync)
                            hooks_.set_sync(false);
                    },
                    !sync);
                item(
                    "Sync   ·   Finished frame",
                    [this] {
                        if (hooks_.set_sync)
                            hooks_.set_sync(true);
                    },
                    sync);
                if (hooks_.switch_player)
                    item("Frame generation only", [this] { sheet_ = 6; });
            } else if (sheet_ == 2 || sheet_ == 3) {
                bool model_menu = sheet_ == 2;
                std::vector<int> indices;
                int count = model_menu ? int(families_.size()) : int(presets_.size());
                for (int i = 0; i < count; i++)
                    if (model_menu || !presets_[i].ui_hidden)
                        indices.push_back(i);
                if (grid_page_ >= int(indices.size()))
                    grid_page_ = 0;
                for (int j = grid_page_; j < std::min(int(indices.size()), grid_page_ + limit); j++) {
                    int i = indices[j];
                    item(
                        model_menu ? families_[i].short_label : (p.automatic ? "Manual   ·   " : "") + presets_[i].label,
                        [this, i, model_menu] {
                            if (model_menu) {
                                if (hooks_.set_family)
                                    hooks_.set_family(i);
                            } else if (hooks_.set_preset)
                                hooks_.set_preset(i);
                        },
                        i == (model_menu ? fi : pi));
                }
                if (int(indices.size()) > limit)
                    item("Next page   ›", [this, limit, model_menu] {
                        grid_page_ += limit;
                        sheet_ = model_menu ? 2 : 3;
                    });
            } else if (sheet_ == 4) {
                for (int i = 0; i < 6; i++)
                    item(
                        compare[i],
                        [this, i] {
                            if (hooks_.set_split)
                                hooks_.set_split(i);
                        },
                        split == i);
                if (!compact_)
                    item("Cycle X-Ray", [this] {
                        if (hooks_.cycle_xray)
                            hooks_.cycle_xray();
                    });
            } else {
                if (sheet_ == 6)
                    item("Switch to primary display frame gen", hooks_.switch_player);
                else
                    item("Reset image adjustments", [this] {
                        if (hooks_.set_image)
                            hooks_.set_image({});
                        if (hooks_.set_strength)
                            hooks_.set_strength(100);
                        if (hooks_.reset_image_extras)
                            hooks_.reset_image_extras();
                        if (hooks_.save_settings)
                            hooks_.save_settings();
                    });
            }
            item("Cancel", [] {});
            const int row_h = 36, gap = 2, pad = 6;
            const int total_h = int(items.size()) * row_h + std::max(0, int(items.size()) - 1) * gap;
            box(x - pad, y - pad, w + pad * 2, total_h + pad * 2, panel, border, 12);
            for (auto &it : items) {
                bool hot = link(x, y, w, row_h, it.name, [this, fn = std::move(it.fn)] {
                    sheet_ = 0;
                    fn();
                });
                box(x, y, w, row_h, hot || it.active ? green : card, hot || it.active ? lime : border, 8);
                label(x + 14, y, w - 42, row_h, it.name, 2, it.active ? lime : white);
                if (it.active) label(x + w - 31, y, 26, row_h, "✓", 2, lime, DT_CENTER);
                y += row_h + gap;
            }
            link(0, 0, W, H, "Dismiss", [this] { sheet_ = 0; });
        }
    }
    RestoreDC(dc, state);
    // Use physical pixels after DPI mapping, just as PanelStrip does. Draw
    // last so separators and the pipeline grid cannot break either rail.
    const RECT frame{0, 0, panel_w_, panel_h_};
    const COLORREF old_rail = SetDCBrushColor(dc, wire);
    FrameRect(dc, &frame, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    SetDCBrushColor(dc, old_rail);
    BitBlt(screen, 0, 0, panel_w_, panel_h_, dc, 0, 0, SRCCOPY);
    last_paint_sig_ = build_paint_signature();
}
