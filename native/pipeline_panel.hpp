// Private implementation of OverlayControlPanel. Keep hit testing in physical
// coordinates. All layout below uses the reference's 96-DPI coordinates.
using Step = hexen::pipeline::Stage;
using Action = std::function<void()>;
bool classic_ = false, expanded_ = false;
Step selected_ = Step::Rate;
int tab_ = 0, sheet_ = 0, grid_page_ = 0;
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
                   card = RGB(32, 36, 42), border = RGB(77, 87, 98), white = RGB(241, 243, 246),
                   muted = RGB(195, 205, 217), lime = RGB(188, 246, 113), blue = RGB(118, 196, 255),
                   purple = RGB(190, 155, 255), green = RGB(33, 45, 30), wire = RGB(71, 83, 93);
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
    auto toggle = [&](int x, int y, bool on) {
        box(x, y, 32, 18, on ? lime : wire, on ? lime : wire, 18);
        box(x + (on ? 17 : 3), y + 3, 12, 12, on ? left : white, on ? left : white, 12);
    };
    auto number = [](double v) {
        char tmp[32];
        std::snprintf(tmp, sizeof(tmp), "%.1f", v);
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
    auto dims = [](auto g) { return std::to_string(g.w) + " × " + std::to_string(g.h); };
    const std::string grids =
        valid ? std::to_string(g1.w) + (p.pair ? " → " + std::to_string(g2.w) : "") : "Waiting";
    const std::string mode = sync ? "Sync" : "Async", rate = hexen::update_label(p.effective());
    const std::string out = hooks_.active_output ? hooks_.active_output() : "Waiting";
    int split = hooks_.get_split ? hooks_.get_split() : 0;
    static constexpr const char *compare[] = {"Off", "50%", "25%", "75%", "Cursor", "Loupe"};
    const std::string summary = p.enabled ? model + " · " + grids + " · " + mode +
                                                (sync ? (p.midpoint ? " · Frame gen" : "") : " · " + rate)
                                : lens    ? "Lens preview only"
                                          : "Bypass";
    auto slider = [&](int x, int y, int w, int index, int val, std::string name) {
        label(x, y, w - 50, 24, name);
        label(x + w - 50, y, 50, 24, std::to_string(val) + "%", 4, lime, DT_RIGHT);
        int hi = slider_max(index, focus), lo = slider_min(index, hi);
        int d = MulDiv(val - lo, w, hi - lo);
        box(x, y + 31, w, 4, wire, wire, 4);
        if (d > 0)
            box(x, y + 31, d, 4, lime, lime, 4);
        box(x + d - 6, y + 27, 12, 12, lime, left, 12);
        hit(x, y + 21, w, 24, name, K::Slider, index);
    };
    auto open = [this](S s, int t = 0) {
        selected_ = s;
        tab_ = t;
        sheet_ = 0;
        if (compact_)
            toggle_compact();
    };
    auto advanced = [this](K page) {
        page_ = page;
        classic_ = true;
        reflow();
    };
    // The layered HWND is rectangular, like the ticker. Initialize every
    // pixel on each pass, including the corners of a reused back buffer.
    const RECT background{0, 0, W, H};
    SetDCBrushColor(dc, panel);
    FillRect(dc, &background, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    // Frameless top-left specular shoulder accent along the HUD border where the protruding
    // glowing-X emblem perches — dynamically tinted by the surrounding screen environment!
    // Starts inset at (3, 2)/(2, 3) so the 1px outer rail and corner pixel (1, 1) stay untouched.
    {
        const auto env = hooks_.screen_env ? hooks_.screen_env->read() : ScreenSpecularEnv::Snapshot{};
        const COLORREF glow_edge = RGB(
            std::clamp(int(72 + env.top_r * 78 + env.peak_r * 65), 0, 255),
            std::clamp(int(58 + env.top_g * 68 + env.peak_g * 52), 0, 255),
            std::clamp(int(64 + env.top_b * 72 + env.peak_b * 52), 0, 255));
        const COLORREF glow_soft = RGB(
            std::clamp(int(42 + env.top_r * 44 + env.peak_r * 30), 0, 255),
            std::clamp(int(40 + env.top_g * 40 + env.peak_g * 26), 0, 255),
            std::clamp(int(46 + env.top_b * 44 + env.peak_b * 28), 0, 255));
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
            const bool hot = hit(x,hy-15,w,30,name,lens ? K::HideLens : K::FoldStrip,1);
            box(x,hy-15,w,30,lens ? green : card,hot || lens ? lime : border);
            label(x,hy-15,w,30,compact_ ? (lens ? "Fold" : "Lens") : name,1,lens ? lime : white,DT_CENTER);
        }
        if (!compact_) {
            label(210, hy - 11, hooks_.lens_feed ? 40 : 170, 22,
                  hooks_.lens_feed || tel.arch_badge.empty() ? "R28" : "R28  ·  " + tel.arch_badge, 4, muted);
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
            slider(16, 164, 322, 0, strength, "Strength");
            line(16, 216, 338, 216, border);
            const bool warp = !sync && hooks_.can_framewarp && hooks_.can_framewarp();
            label(16, 219, warp ? 114 : 220, 40, "Local motion", 2);
            toggle(warp ? 132 : 306, 230, p.motion);
            hit(12, 219, warp ? 155 : 331, 40, "Local motion", K::ToggleLocalMotion);
            if (warp) {
                const bool automatic = hooks_.framewarp();
                const char* name = automatic ? "Framewarp Auto" : "Framewarp Off";
                const bool hot = link(175,219,168,40,name,hooks_.toggle_framewarp);
                box(177,222,161,33,automatic ? green : card,automatic || hot ? lime : border);
                label(177,222,161,33,name,2,automatic ? lime : white,DT_CENTER);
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
                    sub = p.motion ? "Align edit" : "Local off";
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
                bool active = s == selected_ || (!p.pair && s == S::P1 && selected_ == S::P2);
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
                        int y = top + nh / 2;
                        for (int x = 102; x < 197; x += 6)
                            line(x, y, x + 3, y, blue);
                        box(122, y - 10, 52, 20, left, border);
                        label(122, y - 10, 52, 20, "GUIDE", 4, blue, DT_CENTER);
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
            auto title = [&](std::string a, std::string b, std::string c = "") {
                label(413, 166, 354, 32, a, 3);
                label(413, 200, 354, 21, b, 1, muted);
                label(413, 220, 354, 21, c, 1, muted);
            };
            int y = 254;
            auto option = [&](std::string a, std::string b, bool on, K k, int v = 0, Action fn = {}, bool available = true) {
                bool hot = available && (fn ? link(413, y, 354, 51, a, std::move(fn)) : hit(413, y, 354, 51, a, k, v));
                box(413, y, 354, 51, on ? green : RGB(28, 31, 34), on ? lime : hot ? muted : border, 15);
                label(426, y + 5, 289, 20, a, 2, on ? lime : white);
                label(426, y + 24, 290, 21, b, 0, muted);
                label(723, y, 41, 51, !available ? "—" : on ? "✓" : "›", 3, on ? lime : muted, DT_CENTER);
                y += 56;
            };
            auto go = [&](std::string a, std::string b, S s) {
                option(a, b, false, K::Navigate, 0, [open, s] { open(s); });
            };
            auto more = [&](std::string a, K k) {
                option(a, "Open detailed controls", false, K::Navigate, 0, [advanced, k] { advanced(k); });
            };
            auto tiles = [&] {
                if (tiles_available())
                    option("Tile refinement", "Use V81 on uncertain motion regions", p.tiles, K::RefineTiles);
                else
                    label(414, y, 352, 36, "Tiles need a V81 motion bundle and eligible motion.", 0, muted);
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
                box(413, y + 8, 354, 79, left, left, 14);
                label(426, y + 15, 330, 21,
                      p.effective() == R::Adaptive ? "ADAPTIVE  ·  SCENE DEPENDENT"
                                                   : "EXAMPLE CADENCE  ·  12 CAPTURES",
                      4, muted);
                for (int i = 0; i < 12; i++)
                    box(426 + 27 * i, y + 41, 23, 16,
                        p.effective() == R::Adaptive                ? blue
                        : p.effective() == R::AdaptiveHalf && i % 2 ? wire
                                                                    : lime,
                        left, 5);
                label(426, y + 60, 330, 21,
                      p.effective() == R::Adaptive ? "Variable intervals"
                                                   : "Green   Fresh request       Grey   Reuse",
                      0, muted);
                y += 103;
                if (p.effective() != R::Full)
                    option("Prediction", "Estimate changes between fresh edits", p.prediction, K::Prediction);
                else
                    go("Motion controls", "Source alignment and frame generation", S::Alignment);
                tiles();
                break;
            case S::P1:
            case S::P2:
            case S::Sampling:
            case S::History:
                title(selected_ == S::History    ? "Neural history"
                      : selected_ == S::Sampling ? "Foveated sampling"
                      : selected_ == S::P2 && p.pair ? "Pass 2"
                                                 : "Quality",
                      p.pair ? "Pass 2 refines the lighting from pass 1."
                             : "One correction per accepted input.",
                      p.sampling && !tel.pair_grids.empty() ? tel.pair_grids : grids);
                // Route shortcuts through the normal manual selection hook.
                // Never assume a fixed manifest order or expose hidden grids.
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
                            bool hot = link(x, y, 173, 50, name, [this, index] { hooks_.set_preset(index); });
                            box(x, y, 173, 50, active ? green : card, active || hot ? lime : border);
                            label(x+11, y+4, 150, 20, name, 2, active ? lime : white);
                            label(x+11, y+24, 150, 21, size, 0, muted);
                            if (active) label(x+137, y+5, 27, 24, "✓", 2, lime, DT_CENTER);
                        };
                        pick(413, detail, "More detail", "320 → 384   ·   2 passes");
                        pick(594, speed, "Faster updates", "448   ·   1 pass");
                        y += 55;
                    }
                }
                option("Processing grids", preset.label, false, K::Navigate, 0, [this] {
                    sheet_ = 3;
                    grid_page_ = 0;
                });
                option("Automatic quality", "Let the worker select a grid", p.automatic, K::ToggleAuto);
                if (history.first >= 0 && !preset.is_tile_ref) {
                    option("Neural history", "Condition network inputs with recent samples", p.history,
                           K::InputHistory, history_toggle);
                    if (p.history)
                        option("History mix", std::to_string(history.second) + "%  ·  Click to cycle",
                               false, K::InputHistory, history_cycle);
                }
                if (!sync && (!p.pair || !foveated::first_only(focus.pair)) && !focus.enabled) {
                    more("Set up first-pass foveation", K::Fovea);
                } else {
                    option("Foveation", sync ? "Prioritize the center" : "First pass only in Async",
                           focus.enabled, K::Foveation);
                    more("Sampling geometry and preview", K::Fovea);
                }
                go("Neural rate", rate, S::Rate);
                break;
            case S::Image:
            case S::Compare:
            case S::Reconstruct: {
                title("Image", "Drag a slider to adjust. Right-click to reset it.",
                      "Look presets, lighting and tone run live on GPU and CPU.");
                auto t = hooks_.get_image ? hooks_.get_image() : overlay_extras::ImageTuning{};
                slider(414, 238, 350, 0, strength, "Strength");
                slider(414, 281, 350, 1, t.lighting, "Lighting");
                slider(414, 324, 350, 2, t.color, "Color");
                slider(414, 367, 350, 3, t.detail, "Detail");
                slider(414, 410, 350, 4, t.highlights, "Highlights");
                y = 458;
                const int tone_v = hooks_.get_nr_tone ? hooks_.get_nr_tone() : 100;
                const int struct_v = hooks_.get_nr_structure ? hooks_.get_nr_structure() : 100;
                const int look_idx = hooks_.get_look_preset ? hooks_.get_look_preset() : 0;
                option(std::string("Look preset   ·   ") + hexen::look::preset_name(look_idx),
                       hexen::look::preset_subtitle(look_idx, tone_v, struct_v),
                       look_idx > 0, K::Navigate, 0,
                       [this] { if (hooks_.cycle_look_preset) hooks_.cycle_look_preset(); },
                       bool(hooks_.cycle_look_preset));
                option("Boost", number(hooks_.get_boost ? hooks_.get_boost() : 1) + "×  ·  Click to cycle",
                       false, K::CycleBoost);
                option("Native reconstruction", "Surface matching with RGB guidance",
                       hooks_.get_native && hooks_.get_native(), K::ToggleNative);
                more("White point, Tone, Structure & HUD", K::Image);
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
                        option("Frame generation", "Insert a midpoint between finished images", p.midpoint,
                               K::FrameGen);
                    else
                        go("Midpoints unavailable", "Needs a waitable two-slot queue", S::System);
                    int hz = hooks_.get_deadline ? hooks_.get_deadline() : 0;
                    option("NPU deadline", hz ? std::to_string(hz) + " Hz" : "Off", hz != 0,
                           K::ToggleDeadline);
                    if (hz)
                        option("Deadline rate", "Click to cycle target", false, K::DeadlineRate);
                    if (p.midpoint)
                        tiles();
                } else {
                    option("Local motion", "Track lighting against the latest source", p.motion,
                           K::ToggleLocalMotion);
                    if (hooks_.can_framewarp && hooks_.can_framewarp()) {
                        const bool enabled = hooks_.framewarp();
                        option(enabled ? "Framewarp   ·   Auto" : "Framewarp   ·   Off",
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
                    option("Surface lock", "Click to change attachment strength", false, K::CycleSurfaceLock);
                    option("Stall-aware refresh", "Update during missed corrections",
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
            case S::Capture:
                title("Capture", tel.capture_status, tel.capture_detail);
                for (auto a : {HexEnTray::AutoCapture, HexEnTray::WindowsCapture, HexEnTray::Duplication})
                    option(a == HexEnTray::AutoCapture      ? "Auto"
                           : a == HexEnTray::WindowsCapture ? "Windows capture"
                                                            : "Desktop duplication",
                           "Choose capture source", false, K::CaptureAction, int(a));
                option("Lock game", "Select the foreground game in three seconds", false, K::CaptureAction,
                       int(HexEnTray::LockGame));
                option("Whole display", "Monitor capture uses the compatible path", false, K::CaptureAction,
                       int(HexEnTray::Monitor));
                option("Retry capture", tel.capture_error, false, K::CaptureAction, int(HexEnTray::Retry));
                if(hooks_.get_cooperation && hooks_.cycle_cooperation) {
                    const int mode=hooks_.get_cooperation();
                    const bool active=mode==5 || (mode && hooks_.cooperation_active && hooks_.cooperation_active());
                    const char* names[]={"Off","Observe","Limit","Adaptive","Align","Local"};
                    option(std::string("DX12 cooperation   ·   ")+names[mode],
                           !mode ? "Optional ReShade add-on   ·   Select to try" :
                           mode==5 ? "Async Overlap   ·   No add-on needed" :
                           !active ? "Waiting for active game and add-on" :
                           mode==1 ? "Connected   ·   Counting submissions" :
                           mode==4 ? "Connected   ·   Align Async corrections" :
                                     "Connected   ·   Pacing game submissions",
                           active,K::Navigate,0,hooks_.cycle_cooperation);
                }
                more("Window timing", K::Capture);
                break;
            case S::Present:
            case S::System: {
                const auto req = hooks_.output ? hooks_.output() : O::Auto;
                title("Graphics backend", "Active    " + out,
                      "Requested    " + std::string(hexen::output_name(req)));
                for (auto renderer : {O::Auto, O::Dx12, O::Vulkan, O::Compatible}) {
                    const bool vk_ok = !hooks_.can_vulkan || hooks_.can_vulkan();
                    bool ok =
                        renderer == O::Compatible ? true
                        : renderer == O::Vulkan   ? (vk_ok && (!hooks_.can_auto_output || hooks_.can_auto_output()))
                                                  : (!hooks_.can_auto_output || hooks_.can_auto_output());
                    option(hexen::output_name(renderer),
                           renderer == O::Vulkan && !vk_ok ? "Requires Vulkan 1.4 driver"
                           : !ok                           ? "Requires X2, a qualified driver and FP16"
                           : renderer == O::Auto           ? "Recommended   ·   Overlap when eligible"
                           : renderer == O::Dx12           ? "Overlap   ·   SDR or HDR window"
                           : renderer == O::Vulkan         ? "Apex 1.4   ·   GMEM + Zero-Copy ION"
                                                           : "CPU reconstruction   ·   Padded DX11",
                           req == renderer, K::Navigate, 0, [this, renderer] {
                               hooks_.set_renderer(renderer);
                           }, ok && bool(hooks_.set_renderer));
                }
                const bool need_lock =
                    (req != O::Compatible) && hooks_.needs_window_lock && hooks_.needs_window_lock();
                if (need_lock && hooks_.lock_game_window) {
                    const bool hot = link(413, y, 354, 44, "Lock game window", hooks_.lock_game_window);
                    box(413, y, 354, 44, green, hot ? white : lime, 13);
                    label(426, y + 4, 290, 18, "Lock game window", 2, lime);
                    label(426, y + 22, 290, 18,
                          req == O::Vulkan ? "Monitor capture blocks Vulkan  ·  Click or Ctrl+Alt+F6"
                                           : "Monitor capture blocks DX12  ·  Click or Ctrl+Alt+F6",
                          0, muted);
                    label(723, y, 41, 44, "›", 3, lime, DT_CENTER);
                    y += 48;
                } else {
                    std::string reason = hooks_.renderer_reason ? hooks_.renderer_reason() : "";
                    RECT explanation{414, y + 2, 765, y + 46};
                    SelectObject(dc, fonts[0]);
                    SetTextColor(dc, muted);
                    DrawTextW(
                        dc,
                        to_wide(reason.empty()
                                    ? (req == O::Vulkan
                                           ? "Vulkan 1.4 Apex uses on-chip GMEM, QCOM Box, and Zero-Copy ION."
                                           : "Overlap starts Hexagon work while DX12 waits for a free slot.")
                                    : reason).c_str(),
                        -1, &explanation, DT_WORDBREAK | DT_NOPREFIX);
                    y += 48;
                }
                more("Capture and presentation timing", K::Capture);
                option("Share CPU", "Reduce pressure on emulated games",
                       hooks_.get_share_cpu && hooks_.get_share_cpu(), K::ShareCpu);
                option("Lens",
                       lens ? "Preview only   ·   Click to resize or fold"
                            : "Open preview and pause full effect",
                       lens, K::FoldStrip, 1);
                break;
            }
            default:
                title("Diagnostics", tel.capture_status, tel.capture_detail);
                for (auto row : std::vector<std::pair<std::string, std::string>>{
                         {"Neural inference", number(tel.npu_ms) + " ms"},
                         {"Fresh corrections", number(tel.fresh_hz) + " / s"},
                         {"Suppressed", number(tel.suppressed_pct) + "%"},
                         {"NPU power", tel.npu_watts < 0 ? "Unavailable" : number(tel.npu_watts) + " W"},
                         {"SoC power", tel.soc_watts < 0 ? "Unavailable" : number(tel.soc_watts) + " W"},
                         {"SoC energy / fresh edit", p.enabled && tel.soc_watts > 0 && tel.fresh_hz > 0
                             ? number(1000.0 * tel.soc_watts / tel.fresh_hz) + " mJ" : "Unavailable"}}) {
                    label(414, y, 210, 30, row.first);
                    label(630, y, 135, 30, row.second, 1, lime, DT_RIGHT);
                    line(414, y + 30, 765, y + 30, border);
                    y += 31;
                }
                if (!tel.calibrated_objective.empty() || !tel.calibrated_fallback_reason.empty()) {
                    const std::string cal_val = !tel.calibrated_objective.empty()
                        ? (tel.calibrated_fallback_reason.empty() || tel.calibrated_fallback_reason == "none"
                               ? tel.calibrated_objective
                               : tel.calibrated_objective + " · " + tel.calibrated_fallback_reason)
                        : tel.calibrated_fallback_reason;
                    label(414, y, 102, 30, "Calibration");
                    label(518, y, 247, 30, cal_val, 1, lime, DT_RIGHT);
                    line(414, y + 30, 765, y + 30, border);
                    y += 32;
                }
                y += 9;
                option("Ticker", "Usage tips and counters", !(folded_ & 2), K::FoldStrip, 2);
                option("Pin app", tel.current_app_exe, tel.current_app_pinned, K::PinApp);
                more("Inspection and power details", K::Tools);
                more("All controls", K::Presets);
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
                        model_menu ? families_[i].short_label : (p.automatic?"Manual   ·   ":"")+presets_[i].label,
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
