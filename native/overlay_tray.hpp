#pragma once
#include <windows.h>
#include <shellapi.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <stdexcept>
#include <vector>

// Own a real, hidden top-level window so Explorer broadcasts TaskbarCreated
// after restarting. All shell interaction stays on the UI thread.
class HexEnTray {
public:
    enum Action { Panel = 1, Toggle, Mini, Previous, Next, Import, Exit, Reveal, Imported,
                  Compact, Retry, LockGame, Monitor, AutoCapture, WindowsCapture, Duplication, DiagReport, SwitchPlayer };
    std::function<std::wstring()> capture_summary;
    bool frame_gen_only=false;
    HexEnTray() = default;
    HexEnTray(const HexEnTray&) = delete;
    HexEnTray& operator=(const HexEnTray&) = delete;
    ~HexEnTray() { close(); }

    // Tray startup controls visibility and bypass. Every interactive player
    // still needs a route back when the user hides the panel.
    static bool interactive(bool tray_start, int run_seconds, int session_seconds, bool log_session) {
        return tray_start || (run_seconds==0 && !(log_session && session_seconds>0));
    }

    // False means a running instance has been asked to show its controls.
    bool claim() {
        lock_ = CreateMutexW(nullptr, FALSE, L"Local\\HexEn.Tray.v1");
        if (!lock_) throw std::runtime_error("Cannot open the HexEn tray mutex");
        if (GetLastError()!=ERROR_ALREADY_EXISTS) return true;
        for (int i=0; i<40; ++i) {
            if (HWND other = FindWindowW(window_class, nullptr)) {
                if (PostMessageW(other, reveal, 0, 0)) return false;
            }
            Sleep(50);
        }
        throw std::runtime_error("A HexEn tray instance is starting or closing. Try again shortly.");
    }

    void start(const std::atomic<bool>& enabled, std::function<void(Action)> send, bool setup = false) {
        setup_ = setup;
        enabled_ = &enabled;
        send_ = std::move(send);
        created_ = RegisterWindowMessageW(L"TaskbarCreated");
        WNDCLASSW wc{};
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpfnWndProc = dispatch;
        wc.lpszClassName = window_class;
        if (!RegisterClassW(&wc) && GetLastError()!=ERROR_CLASS_ALREADY_EXISTS)
            throw std::runtime_error("Cannot register tray window");
        window_ = CreateWindowExW(WS_EX_TOOLWINDOW,window_class,L"HexEn",WS_POPUP,
                                  0,0,0,0,nullptr,nullptr,wc.hInstance,this);
        if (!window_) throw std::runtime_error("Cannot create tray window");
        icon_ = static_cast<HICON>(LoadImageW(wc.hInstance, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                             GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
        build_state_icons(wc.hInstance);
        if (!publish(NIM_ADD))
            throw std::runtime_error("Windows notification area unavailable. Run HexEn-Tray.cmd on the unlocked desktop.");
    }

    void refresh() {
        if (window_ && !publish(NIM_MODIFY)) retry();
    }

    // Keep the tray icon's green glow & corner dot synchronized with live effect state
    // without issuing redundant Shell_NotifyIconW updates when unchanged.
    void sync_active(bool active) {
        if (!window_) return;
        const bool eff = active && !setup_ && !fse_warning_;
        if (!has_published_ || last_active_ != eff) refresh();
    }

    // Load 256x256 straight BGRA8 pixels from icon resource 101 (with file fallback in tests).
    static bool load_icon_256(HINSTANCE inst, std::vector<uint32_t>& out) {
        constexpr int N = 256;
        HICON hicon = static_cast<HICON>(LoadImageW(
            inst ? inst : GetModuleHandleW(nullptr), MAKEINTRESOURCEW(101), IMAGE_ICON, N, N, LR_DEFAULTCOLOR));
#ifdef HEXEN_PANEL_TESTS
        if (!hicon) {
            hicon = static_cast<HICON>(LoadImageW(
                nullptr, L"native\\hexen.ico", IMAGE_ICON, N, N, LR_LOADFROMFILE | LR_DEFAULTCOLOR));
        }
#endif
        if (!hicon) return false;
        ICONINFO ii{};
        bool ok = false;
        if (GetIconInfo(hicon, &ii)) {
            if (ii.hbmColor) {
                HDC dc = CreateCompatibleDC(nullptr);
                if (dc) {
                    BITMAPINFO bi{};
                    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                    bi.bmiHeader.biWidth = N;
                    bi.bmiHeader.biHeight = -N;
                    bi.bmiHeader.biPlanes = 1;
                    bi.bmiHeader.biBitCount = 32;
                    bi.bmiHeader.biCompression = BI_RGB;
                    out.resize(size_t(N) * size_t(N));
                    ok = GetDIBits(dc, ii.hbmColor, 0, N, out.data(), &bi, DIB_RGB_COLORS) == N;
                    DeleteDC(dc);
                }
            }
            if (ii.hbmColor) DeleteObject(ii.hbmColor);
            if (ii.hbmMask) DeleteObject(ii.hbmMask);
        }
        DestroyIcon(hicon);
        return ok;
    }

    // Synthesize a crisp notification-area BGRA8 icon from the 256x256 master artwork:
    //   - active == true:  green rings ignite with a conspicuous neon-emerald glow + glowing green corner dot
    //   - active == false: green rings are muted/unlit (no glow) + matte grey corner dot
    static void render_tray_icon_bgra(const uint32_t* src256, int out_w, int out_h, bool active,
                                      std::vector<uint32_t>& out_bgra) {
        constexpr int N = 256;
        if (!src256 || out_w <= 0 || out_h <= 0) { out_bgra.clear(); return; }

        // 1. Identify green ring pixels & compute exact 2D Euclidean distance field (O(N^2)).
        std::vector<float> green_dist(size_t(N) * N, 1e9f);
        if (active) {
            constexpr float kInf = 1e12f;
            std::vector<float> tmp(size_t(N) * N, kInf);
            std::vector<int> v(N);
            std::vector<float> z(N + 1);
            auto dt1d = [&](const float* f, float* d, int n) {
                int k = 0;
                v[0] = 0;
                z[0] = -1e20f;
                z[1] = 1e20f;
                for (int q = 1; q < n; ++q) {
                    float s = 0.0f;
                    for (;;) {
                        const int vk = v[k];
                        s = ((f[q] + float(q * q)) - (f[vk] + float(vk * vk))) / float(2 * (q - vk));
                        if (s <= z[k]) {
                            if (--k < 0) { k = 0; break; }
                        } else break;
                    }
                    ++k;
                    v[k] = q;
                    z[k] = s;
                    z[k + 1] = 1e20f;
                }
                k = 0;
                for (int q = 0; q < n; ++q) {
                    while (z[k + 1] < float(q)) ++k;
                    const float diff = float(q - v[k]);
                    d[q] = diff * diff + f[v[k]];
                }
            };
            std::vector<float> fcol(N), dcol(N);
            for (int y = 0; y < N; ++y) {
                for (int x = 0; x < N; ++x) {
                    const uint32_t c = src256[size_t(y) * N + x];
                    const int b = c & 255, g = (c >> 8) & 255, r = (c >> 16) & 255, a = (c >> 24) & 255;
                    fcol[x] = (a > 16 && (g - std::max(r, b)) > 16) ? 0.0f : kInf;
                }
                dt1d(fcol.data(), tmp.data() + size_t(y) * N, N);
            }
            for (int x = 0; x < N; ++x) {
                for (int y = 0; y < N; ++y) fcol[y] = tmp[size_t(y) * N + x];
                dt1d(fcol.data(), dcol.data(), N);
                for (int y = 0; y < N; ++y) green_dist[size_t(y) * N + x] = std::sqrt(std::max(0.0f, dcol[y]));
            }
        }

        // 2. Render 256x256 premultiplied float RGBA canvas with green-only glow when active.
        std::vector<float> work(size_t(N) * N * 4u, 0.0f);
        for (int y = 0; y < N; ++y) {
            const float ey = std::clamp(float(std::min(y, N - 1 - y)) / 10.0f, 0.0f, 1.0f);
            for (int x = 0; x < N; ++x) {
                const size_t i = size_t(y) * N + x;
                const uint32_t c = src256[i];
                float fb = float(c & 255) * (1.0f / 255.0f);
                float fg = float((c >> 8) & 255) * (1.0f / 255.0f);
                float fr = float((c >> 16) & 255) * (1.0f / 255.0f);
                float fa = float((c >> 24) & 255) * (1.0f / 255.0f);

                const float g_dom = (fa > 0.04f)
                    ? std::clamp((fg - std::max(fr, fb)) * 3.2f, 0.0f, 1.0f)
                    : 0.0f;
                const float r_dom = (fa > 0.04f)
                    ? std::clamp((fr - std::max(fg, fb)) * 2.8f, 0.0f, 1.0f)
                    : 0.0f;

                float pr = 0.0f, pg = 0.0f, pb = 0.0f, oa = 0.0f;
                if (active) {
                    const float ex = std::clamp(float(std::min(x, N - 1 - x)) / 10.0f, 0.0f, 1.0f);
                    const float bf = ex * ey;
                    const float d = green_dist[i];
                    const float g_core = std::exp(-d * 0.13f);
                    const float g_mid  = std::exp(-d * 0.040f);
                    const float g_wide = std::exp(-d * 0.020f);
                    const float glow_i = (g_core * 0.90f + g_mid * 0.68f + g_wide * 0.30f) * bf;
                    const float glow_a = std::clamp(glow_i * 0.96f, 0.0f, 0.92f);
                    const float hr = std::clamp(0.10f + 0.32f * g_core * g_core, 0.0f, 1.0f);
                    const float hg = 1.00f;
                    const float hb = std::clamp(0.32f + 0.24f * g_core * g_core, 0.0f, 1.0f);

                    if (g_dom > 0.06f) {
                        const float k = std::clamp(g_dom * 1.45f, 0.0f, 1.0f);
                        const float hi = std::clamp(fg * 1.45f, 0.0f, 1.0f);
                        const float nr = std::clamp(0.24f + 0.62f * hi * hi, 0.0f, 1.0f);
                        const float ng = 1.00f;
                        const float nb = std::clamp(0.18f + 0.48f * hi * hi, 0.0f, 1.0f);
                        fr = fr * (1.0f - k) + nr * k;
                        fg = fg * (1.0f - k) + ng * k;
                        fb = fb * (1.0f - k) + nb * k;
                        fa = std::max(fa, std::min(1.0f, g_dom * 1.6f));
                    } else if (fa > 0.01f) {
                        // Calm the red X / dark chrome slightly so the neon green rings dominate,
                        // and flood the dark obsidian cavity behind the X with bright emerald bounce!
                        const float calm = (r_dom > 0.15f) ? 0.80f : 0.88f;
                        fr *= calm; fg *= calm; fb *= calm;
                        const float cavity = (1.0f - 0.78f * r_dom);
                        const float bounce = (g_core * 0.68f + g_mid * 0.42f) * cavity;
                        fr = std::clamp(fr + bounce * 0.16f, 0.0f, 1.0f);
                        fg = std::clamp(fg + bounce * 1.00f, 0.0f, 1.0f);
                        fb = std::clamp(fb + bounce * 0.36f, 0.0f, 1.0f);
                    }
                    const float inv_fa = 1.0f - fa;
                    oa = std::clamp(fa + glow_a * inv_fa, 0.0f, 1.0f);
                    pr = std::clamp(fr * fa + hr * glow_a * inv_fa, 0.0f, oa);
                    pg = std::clamp(fg * fa + hg * glow_a * inv_fa, 0.0f, oa);
                    pb = std::clamp(fb * fa + hb * glow_a * inv_fa, 0.0f, oa);
                } else {
                    if (g_dom > 0.04f) {
                        const float k = std::clamp(g_dom * 1.55f, 0.0f, 1.0f);
                        const float lum = 0.299f * fr + 0.587f * fg + 0.114f * fb;
                        fr = fr * (1.0f - k) + (lum * 0.38f) * k;
                        fg = fg * (1.0f - k) + (lum * 0.42f) * k;
                        fb = fb * (1.0f - k) + (lum * 0.38f) * k;
                    } else {
                        fr *= 0.78f; fg *= 0.78f; fb *= 0.80f;
                    }
                    oa = fa;
                    pr = fr * fa;
                    pg = fg * fa;
                    pb = fb * fa;
                }
                float* dst = work.data() + i * 4u;
                dst[0] = pr; dst[1] = pg; dst[2] = pb; dst[3] = oa;
            }
        }

        // 3. Exact area-box downsample 256x256 -> out_w x out_h in premultiplied RGBA.
        std::vector<float> small(size_t(out_w) * out_h * 4u, 0.0f);
        for (int oy = 0; oy < out_h; ++oy) {
            const float y0 = float(oy) * float(N) / float(out_h);
            const float y1 = float(oy + 1) * float(N) / float(out_h);
            const int iy0 = std::clamp(int(std::floor(y0)), 0, N - 1);
            const int iy1 = std::clamp(int(std::ceil(y1)) - 1, iy0, N - 1);
            for (int ox = 0; ox < out_w; ++ox) {
                const float x0 = float(ox) * float(N) / float(out_w);
                const float x1 = float(ox + 1) * float(N) / float(out_w);
                const int ix0 = std::clamp(int(std::floor(x0)), 0, N - 1);
                const int ix1 = std::clamp(int(std::ceil(x1)) - 1, ix0, N - 1);
                float sr = 0, sg = 0, sb = 0, sa = 0, wt = 0;
                for (int sy = iy0; sy <= iy1; ++sy) {
                    const float wy = std::max(0.0f, std::min(y1, float(sy + 1)) - std::max(y0, float(sy)));
                    if (wy <= 0.0f) continue;
                    for (int sx = ix0; sx <= ix1; ++sx) {
                        const float wx = std::max(0.0f, std::min(x1, float(sx + 1)) - std::max(x0, float(sx)));
                        const float w = wx * wy;
                        if (w <= 0.0f) continue;
                        const float* p = work.data() + (size_t(sy) * N + sx) * 4u;
                        sr += p[0] * w; sg += p[1] * w; sb += p[2] * w; sa += p[3] * w; wt += w;
                    }
                }
                const float inv = (wt > 1e-6f) ? (1.0f / wt) : 0.0f;
                float* d = small.data() + (size_t(oy) * out_w + ox) * 4u;
                d[0] = sr * inv; d[1] = sg * inv; d[2] = sb * inv; d[3] = sa * inv;
            }
        }

        // 4. Composite pixel-native bottom-right corner status dot (glowing green ON / matte grey OFF)
        //    with a crisp dark contrasting collar so it reads cleanly on both dark and light taskbars.
        const float dim = float(std::min(out_w, out_h));
        const float r_dot = std::max(2.4f, dim * 0.165f);
        const float r_collar = r_dot + std::max(1.0f, dim * 0.044f);
        const float pad = (dim >= 24.0f) ? 0.45f : 0.0f;
        const float cx = float(out_w) - r_collar - pad;
        const float cy = float(out_h) - r_collar - pad;

        auto over = [](float& dr, float& dg, float& db, float& da,
                       float sr, float sg, float sb, float sa) {
            const float inv = 1.0f - sa;
            dr = sr * sa + dr * inv;
            dg = sg * sa + dg * inv;
            db = sb * sa + db * inv;
            da = sa + da * inv;
        };

        for (int y = 0; y < out_h; ++y) {
            for (int x = 0; x < out_w; ++x) {
                const float dx = (float(x) + 0.5f) - cx;
                const float dy = (float(y) + 0.5f) - cy;
                const float dist = std::hypot(dx, dy);
                float* px = small.data() + (size_t(y) * out_w + x) * 4u;

                if (active && dist > r_collar - 0.5f && dist < r_collar + std::max(2.5f, dim * 0.14f)) {
                    const float dh = std::max(0.0f, dist - r_collar);
                    const float ha = std::exp(-dh * (2.2f / std::max(1.0f, dim / 16.0f))) * 0.62f;
                    const float inv_da = 1.0f - px[3];
                    px[0] = std::clamp(px[0] + 0.08f * ha * (0.35f + 0.65f * inv_da), 0.0f, 1.0f);
                    px[1] = std::clamp(px[1] + 1.00f * ha * (0.35f + 0.65f * inv_da), 0.0f, 1.0f);
                    px[2] = std::clamp(px[2] + 0.36f * ha * (0.35f + 0.65f * inv_da), 0.0f, 1.0f);
                    px[3] = std::clamp(px[3] + ha * inv_da, 0.0f, 1.0f);
                }

                const float col_a = std::clamp(r_collar + 0.5f - dist, 0.0f, 1.0f) * 0.96f;
                if (col_a > 0.004f) {
                    over(px[0], px[1], px[2], px[3], 0.04f, 0.055f, 0.075f, col_a);
                }

                const float dot_a = std::clamp(r_dot + 0.5f - dist, 0.0f, 1.0f);
                if (dot_a > 0.004f) {
                    const float nx = dx / std::max(1.0f, r_dot);
                    const float ny = dy / std::max(1.0f, r_dot);
                    const float spec = std::exp(-((nx + 0.32f) * (nx + 0.32f) + (ny + 0.32f) * (ny + 0.32f)) * 3.0f);
                    const float rim = std::clamp(dist / std::max(1.0f, r_dot), 0.0f, 1.0f);
                    float dr = 0.0f, dg = 0.0f, db = 0.0f;
                    if (active) {
                        dr = std::clamp(0.06f + 0.72f * spec, 0.0f, 1.0f);
                        dg = std::clamp(0.96f - 0.14f * rim * rim + 0.18f * spec, 0.0f, 1.0f);
                        db = std::clamp(0.36f - 0.12f * rim + 0.50f * spec, 0.0f, 1.0f);
                    } else {
                        const float gval = std::clamp(0.56f + 0.15f * spec - 0.14f * rim * rim, 0.25f, 0.80f);
                        dr = gval * 0.96f;
                        dg = gval * 0.98f;
                        db = gval * 1.02f;
                    }
                    over(px[0], px[1], px[2], px[3], dr, dg, db, dot_a);
                }
            }
        }

        // 5. Un-premultiply to straight BGRA8 for Windows HICON creation.
        out_bgra.resize(size_t(out_w) * out_h);
        for (size_t i = 0; i < size_t(out_w) * out_h; ++i) {
            const float* p = small.data() + i * 4u;
            const float a = std::clamp(p[3], 0.0f, 1.0f);
            float r = 0.0f, g = 0.0f, b = 0.0f;
            if (a > 1e-4f) {
                const float inv_a = 1.0f / a;
                r = std::clamp(p[0] * inv_a, 0.0f, 1.0f);
                g = std::clamp(p[1] * inv_a, 0.0f, 1.0f);
                b = std::clamp(p[2] * inv_a, 0.0f, 1.0f);
            }
            out_bgra[i] = (uint32_t(a * 255.0f + 0.5f) << 24) |
                          (uint32_t(r * 255.0f + 0.5f) << 16) |
                          (uint32_t(g * 255.0f + 0.5f) << 8) |
                          uint32_t(b * 255.0f + 0.5f);
        }
    }

    static HICON create_icon_from_bgra(const uint32_t* bgra, int w, int h) {
        if (!bgra || w <= 0 || h <= 0) return nullptr;
        BITMAPV5HEADER bi{};
        bi.bV5Size = sizeof(BITMAPV5HEADER);
        bi.bV5Width = w;
        bi.bV5Height = -h;
        bi.bV5Planes = 1;
        bi.bV5BitCount = 32;
        bi.bV5Compression = BI_BITFIELDS;
        bi.bV5RedMask = 0x00FF0000u;
        bi.bV5GreenMask = 0x0000FF00u;
        bi.bV5BlueMask = 0x000000FFu;
        bi.bV5AlphaMask = 0xFF000000u;
        void* bits = nullptr;
        HDC sdc = GetDC(nullptr);
        HBITMAP hbm_color = CreateDIBSection(sdc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
        if (sdc) ReleaseDC(nullptr, sdc);
        if (!hbm_color || !bits) {
            if (hbm_color) DeleteObject(hbm_color);
            return nullptr;
        }
        std::memcpy(bits, bgra, size_t(w) * size_t(h) * 4u);
        const int mask_stride = ((w + 15) / 16) * 2;
        std::vector<uint8_t> mask_bits(size_t(mask_stride) * size_t(h), 0u);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                if (((bgra[size_t(y) * w + x] >> 24) & 255u) == 0u) {
                    mask_bits[size_t(y) * mask_stride + (x >> 3)] |= uint8_t(0x80u >> (x & 7));
                }
            }
        }
        HBITMAP hbm_mask = CreateBitmap(w, h, 1, 1, mask_bits.data());
        ICONINFO ii{};
        ii.fIcon = TRUE;
        ii.hbmMask = hbm_mask;
        ii.hbmColor = hbm_color;
        HICON hicon = hbm_mask ? CreateIconIndirect(&ii) : nullptr;
        if (hbm_mask) DeleteObject(hbm_mask);
        DeleteObject(hbm_color);
        return hicon;
    }

    // Warn from the Windows notification area when an Exclusive Fullscreen game hides the overlay.
    // Must be called on the UI thread (the thread that owns window_).
    void set_fse_warning(bool active, const std::wstring& app_name = {}, bool pop_balloon = false) {
        const bool changed = (fse_warning_ != active) || (active && !app_name.empty() && fse_app_ != app_name);
        fse_warning_ = active;
        if (active) {
            if (!app_name.empty()) fse_app_ = app_name;
        } else {
            fse_app_.clear();
        }
        if (!window_) return;
        if (active && pop_balloon) {
            NOTIFYICONDATAW info = data_;
            info.cbSize = sizeof(info);
            info.hWnd = window_;
            info.uID = 1;
            info.uFlags = NIF_ICON | NIF_INFO | NIF_TIP | NIF_SHOWTIP;
            info.hIcon = icon_off_ ? icon_off_ : (icon_ ? icon_ : LoadIconW(nullptr, MAKEINTRESOURCEW(32512)));
            info.dwInfoFlags = NIIF_WARNING | NIIF_NOSOUND;
            lstrcpynW(info.szTip, L"HexEn   |   Paused for Exclusive Fullscreen (use Borderless)", 128);
            lstrcpynW(info.szInfoTitle, L"HexEn — Paused for Exclusive Fullscreen", 64);
            std::wstring body = fse_app_.empty()
                ? L"Exclusive Fullscreen blocks external overlays. HexEn paused its UI and effect — switch the game to Borderless Windowed mode, then press Ctrl+Alt+F8 or Insert."
                : (fse_app_ + L" is in Exclusive Fullscreen, which clashes with external overlays. HexEn paused its UI and effect — switch to Borderless Windowed mode, then press Ctrl+Alt+F8 or Insert.");
            lstrcpynW(info.szInfo, body.c_str(), 256);
            if (Shell_NotifyIconW(NIM_MODIFY, &info)) {
                last_active_ = false;
                has_published_ = true;
            }
        } else if (changed) {
            refresh();
        }
    }

    // The wizard owns its picker and progress console. Never pass a user
    // selected path through a command line or block the overlay's event loop.
    void import_weights(const std::filesystem::path& root) {
        if (import_) return;
        wchar_t system[MAX_PATH]{};
        UINT len = GetSystemDirectoryW(system, MAX_PATH);
        std::error_code ec;
        if (!len || len >= MAX_PATH || !std::filesystem::is_regular_file(root/L"Onboard-DLSS5.cmd",ec)) {
            MessageBoxW(window_,L"Keep HexEn with its Onboard-DLSS5.cmd and scripts folder.",
                        L"HexEn setup",MB_ICONERROR);
            return;
        }
        auto cmd = std::filesystem::path(system)/L"cmd.exe";
        wchar_t args[] = L"cmd.exe /d /c .\\Onboard-DLSS5.cmd --tray-import --no-launch";
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(cmd.c_str(),args,nullptr,nullptr,FALSE,CREATE_NEW_CONSOLE,
                            nullptr,root.c_str(),&si,&pi)) {
            MessageBoxW(window_,L"Could not start the importer. Open Onboard-DLSS5.cmd in the HexEn folder.",
                        L"HexEn setup",MB_ICONERROR);
            return;
        }
        CloseHandle(pi.hThread);
        import_=pi.hProcess;
        SetTimer(window_,2,1000,nullptr);
        refresh();
    }

    void close() {
        if (window_) {
            KillTimer(window_,1);
            KillTimer(window_,2);
            Shell_NotifyIconW(NIM_DELETE,&data_);
            DestroyWindow(window_);
            window_ = nullptr;
        }
        if (icon_on_) DestroyIcon(icon_on_);
        icon_on_ = nullptr;
        if (icon_off_) DestroyIcon(icon_off_);
        icon_off_ = nullptr;
        if (icon_) DestroyIcon(icon_);
        icon_=nullptr;
        has_published_ = false;
        last_active_ = false;
        if (import_) CloseHandle(import_);
        import_=nullptr;
        if (lock_) CloseHandle(lock_);
        lock_ = nullptr;
    }

private:
    static constexpr const wchar_t* window_class = L"HexEn.TrayWindow.v1";
    static constexpr UINT notify = WM_APP+80, reveal = WM_APP+81;
    HANDLE lock_ = nullptr;
    HWND window_ = nullptr;
    HICON icon_ = nullptr;
    HICON icon_on_ = nullptr;
    HICON icon_off_ = nullptr;
    bool has_published_ = false;
    bool last_active_ = false;
    HANDLE import_ = nullptr;
    bool setup_ = false;
    bool fse_warning_ = false;
    std::wstring fse_app_;
    NOTIFYICONDATAW data_{};
    UINT created_ = 0;
    bool version4_ = false;
    int retries_ = 0;
    const std::atomic<bool>* enabled_ = nullptr;
    std::function<void(Action)> send_;

    void build_state_icons(HINSTANCE inst) {
        if (icon_on_) { DestroyIcon(icon_on_); icon_on_ = nullptr; }
        if (icon_off_) { DestroyIcon(icon_off_); icon_off_ = nullptr; }
        std::vector<uint32_t> raw256;
        if (!load_icon_256(inst, raw256)) return;
        const int w = std::max(16, GetSystemMetrics(SM_CXSMICON));
        const int h = std::max(16, GetSystemMetrics(SM_CYSMICON));
        std::vector<uint32_t> bgra;
        render_tray_icon_bgra(raw256.data(), w, h, true, bgra);
        icon_on_ = create_icon_from_bgra(bgra.data(), w, h);
        render_tray_icon_bgra(raw256.data(), w, h, false, bgra);
        icon_off_ = create_icon_from_bgra(bgra.data(), w, h);
    }

    bool publish(DWORD op) {
        const bool active = enabled_ && enabled_->load(std::memory_order_relaxed);
        const bool eff_active = active && !setup_ && !fse_warning_;
        data_.cbSize = sizeof(data_);
        data_.hWnd = window_;
        data_.uID = 1;
        data_.uFlags = NIF_ICON|NIF_MESSAGE|NIF_TIP|NIF_SHOWTIP;
        data_.uCallbackMessage = notify;
        data_.hIcon = eff_active ? (icon_on_ ? icon_on_ : icon_) : (icon_off_ ? icon_off_ : icon_);
        if (!data_.hIcon) data_.hIcon = LoadIconW(nullptr,MAKEINTRESOURCEW(32512));
        lstrcpynW(data_.szTip,
                 fse_warning_ ? L"HexEn   |   Paused for Exclusive Fullscreen (use Borderless)" :
                 frame_gen_only ? (active ? L"HexEn   |   Frame generation" : L"HexEn   |   Frame generation paused") :
                 import_ ? L"HexEn   |   Import in progress" :
                 setup_ ? L"HexEn   |   Click to import weights" : active ? L"HexEn   |   Enabled" : L"HexEn   |   Paused",128);
        if (!Shell_NotifyIconW(op,&data_)) return false;
        last_active_ = eff_active;
        has_published_ = true;
        if (op==NIM_ADD) {
            data_.uVersion = NOTIFYICON_VERSION_4;
            version4_ = Shell_NotifyIconW(NIM_SETVERSION,&data_) != FALSE;
        }
        KillTimer(window_,1);
        retries_ = 0;
        return true;
    }
    void retry() {
        if (++retries_<=10) SetTimer(window_,1,1000,nullptr);
        else {
            KillTimer(window_,1);
            send_(Reveal);
        }
    }
    void menu(POINT pt) {
        HMENU m = CreatePopupMenu();
        if (!m) return;
        if (fse_warning_) {
            std::wstring warn = fse_app_.empty()
                ? L"Paused for Exclusive Fullscreen — switch game to Borderless"
                : (L"Paused for Exclusive Fullscreen (" + fse_app_ + L") — switch to Borderless");
            AppendMenuW(m, MF_STRING | MF_GRAYED, 0, warn.c_str());
            AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        }
        if (frame_gen_only) {
            AppendMenuW(m,MF_STRING|MF_GRAYED,0,L"HexEn · Standalone frame generation");
            AppendMenuW(m,MF_STRING,Panel,L"Show or hide controls\tInsert");
            AppendMenuW(m,MF_STRING,Toggle,enabled_->load() ? L"Pause frame generation\tCtrl+Alt+F8" : L"Resume frame generation\tCtrl+Alt+F8");
        } else if (!setup_) {
            AppendMenuW(m,MF_STRING,Panel,L"Show or hide controls\tInsert");
            AppendMenuW(m,MF_STRING,Toggle,enabled_->load() ? L"Pause enhancement\tCtrl+Alt+F8" : L"Enable enhancement\tCtrl+Alt+F8");
            AppendMenuW(m,MF_STRING,Compact,L"Toggle compact controls");
            AppendMenuW(m,MF_STRING,Mini,L"Toggle status pill\tCtrl+Alt+N");
            if (capture_summary) {
                AppendMenuW(m,MF_SEPARATOR,0,nullptr);
                AppendMenuW(m,MF_STRING|MF_GRAYED,0,capture_summary().c_str());
                AppendMenuW(m,MF_STRING,Retry,L"Retry capture");
                AppendMenuW(m,MF_STRING,LockGame,L"Lock to foreground in 3 seconds");
                AppendMenuW(m,MF_STRING,Monitor,L"Use whole display");
                AppendMenuW(m,MF_STRING,AutoCapture,L"Capture automatically");
                AppendMenuW(m,MF_STRING,WindowsCapture,L"Use Windows Graphics Capture");
                AppendMenuW(m,MF_STRING,Duplication,L"Use Desktop Duplication (DXGI)");
            }
            AppendMenuW(m,MF_SEPARATOR,0,nullptr);
            AppendMenuW(m,MF_STRING,Previous,L"Previous preset");
            AppendMenuW(m,MF_STRING,Next,L"Next preset");
            AppendMenuW(m,MF_SEPARATOR,0,nullptr);
        }
        AppendMenuW(m,MF_STRING|(import_ ? MF_GRAYED : 0),SwitchPlayer,
                    frame_gen_only ? L"Return to enhancement tray..." : L"Frame generation only (primary display)");
        if (!frame_gen_only) AppendMenuW(m,MF_STRING|(import_ ? MF_GRAYED : 0),Import,
                    import_ ? L"Import in progress..." : L"Import weights...");
        if (!frame_gen_only) AppendMenuW(m,MF_STRING,DiagReport,L"Copy diagnostic report (GitHub/forums)");
        AppendMenuW(m,MF_SEPARATOR,0,nullptr);
        AppendMenuW(m,MF_STRING,Exit,L"Exit HexEn\tCtrl+Alt+F12");
        if (pt.x==-1 && pt.y==-1) GetCursorPos(&pt);
        SetForegroundWindow(window_);
        UINT id = TrackPopupMenuEx(m,TPM_RIGHTBUTTON|TPM_RETURNCMD|TPM_NONOTIFY,
                                   pt.x,pt.y,window_,nullptr);
        DestroyMenu(m);
        PostMessageW(window_,WM_NULL,0,0);
        if ((id>=Panel && id<=Exit) || (id>=Compact && id<=SwitchPlayer)) send_(static_cast<Action>(id));
        else Shell_NotifyIconW(NIM_SETFOCUS,&data_);
    }
    static LRESULT CALLBACK dispatch(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg==WM_NCCREATE) {
            auto cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        }
        auto s = reinterpret_cast<HexEnTray*>(GetWindowLongPtrW(hwnd,GWLP_USERDATA));
        if (!s || !s->window_) return DefWindowProcW(hwnd,msg,wp,lp);
        if ((s->created_ && msg==s->created_) || (msg==WM_TIMER && wp==1)) {
            if (!s->publish(NIM_ADD) && !s->publish(NIM_MODIFY)) s->retry();
            return 0;
        }
        if (msg==WM_TIMER && wp==2) {
            if (s->import_ && WaitForSingleObject(s->import_,0)==WAIT_OBJECT_0) {
                DWORD code=1;
                GetExitCodeProcess(s->import_,&code);
                KillTimer(hwnd,2);
                CloseHandle(s->import_);
                s->import_=nullptr;
                s->refresh();
                if (!code) s->send_(Imported);
                else if (code==4) MessageBoxW(hwnd,L"These preset folders already exist. HexEn left them unchanged. "
                                                   L"Choose a different model or check the models folder.",
                                              L"HexEn setup",MB_ICONINFORMATION);
                else if (code!=3) MessageBoxW(hwnd,L"Import did not finish. Check the setup console and try Import weights again.",
                                              L"HexEn setup",MB_ICONWARNING);
            }
            return 0;
        }
        if (msg==reveal) { s->refresh(); s->send_(Reveal); return 0; }
        if (msg==WM_CLOSE) { s->send_(Exit); return 0; }
        if (msg==notify) {
            const UINT event=LOWORD(lp);
            if (event==NIN_SELECT || event==NIN_KEYSELECT || (!s->version4_ && event==WM_LBUTTONUP))
                s->send_(Panel);
            if (!s->version4_ && event==WM_RBUTTONUP) s->menu({-1,-1});
            if (event==WM_CONTEXTMENU) s->menu({short(LOWORD(wp)),short(HIWORD(wp))});
            return 0;
        }
        return DefWindowProcW(hwnd,msg,wp,lp);
    }
};
