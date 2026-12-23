// Standalone ARM64 display lab. Only accepts the synthetic DX11 test window.
// No QNN headers, game capture, frame export, or changes to display settings.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <d3d11on12.h>
#include <d3dcompiler.h>
#include <dcomp.h>
#include <dxgi1_6.h>
#include <roapi.h>
#include <winstring.h>
#define boolean bool
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#undef boolean
#include <wrl/client.h>
#include <atomic>
#include <iostream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <vector>
#include "json.hpp"
#include "correction_cadence.hpp"
#include "gpu_readback.hpp"
#define HEXEN_HDR_WIN32_QUERY 1
#include "hdr_pipeline.hpp"
#include "universal_teacher_engine.hpp"
#include "hybrid_shader.hpp"
#include "effect_cadence.hpp"
#include "submission_window.hpp"
#include "vk_correction_pacing.hpp"

namespace Capture = ABI::Windows::Graphics::Capture;
namespace DirectX = ABI::Windows::Graphics::DirectX;
using Microsoft::WRL::ComPtr;
using Json = nlohmann::json;
namespace {
using Tex = ComPtr<ID3D11Texture2D>;
using Rtv = ComPtr<ID3D11RenderTargetView>;
using View = ComPtr<ID3D11ShaderResourceView>;
using Query = ComPtr<ID3D11Query>;

int64_t tick() {
    LARGE_INTEGER v;
    QueryPerformanceCounter(&v);
    return v.QuadPart;
}
const int64_t hz = []() {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return f.QuadPart;
}();
double now_ms() {
    return tick() * 1000. / hz;
}
void hr_check(HRESULT hr, const char* op) {
    if (FAILED(hr)) {
        std::ostringstream s;
        s << op << " HRESULT 0x" << std::hex << unsigned(hr);
        throw std::runtime_error(s.str());
    }
}
#include "wgc_capture.hpp"
#include "async_vulkan.hpp"
#include "live_hybrid.hpp"

constexpr auto fp = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr auto bgra = DXGI_FORMAT_B8G8R8A8_UNORM;
auto space(DXGI_FORMAT f) {
    return f == fp ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
}
struct Device {
    ComPtr<IDXGIFactory2> factory;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput> output;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    DXGI_OUTPUT_DESC desc{};
    Json info;
    Device(int index) {
        hr_check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "factory");
        int count = 0;
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> a;
            HRESULT hr = factory->EnumAdapters1(i, &a);
            if (hr == DXGI_ERROR_NOT_FOUND)
                break;
            hr_check(hr, "adapter");
            for (UINT j = 0;; ++j) {
                ComPtr<IDXGIOutput> o;
                hr = a->EnumOutputs(j, &o);
                if (hr == DXGI_ERROR_NOT_FOUND)
                    break;
                hr_check(hr, "output");
                DXGI_OUTPUT_DESC od{};
                if (FAILED(o->GetDesc(&od)) || !od.AttachedToDesktop)
                    continue;
                if (count++ == index) {
                    adapter = a;
                    output = o;
                    desc = od;
                }
            }
        }
        if (!output)
            throw std::runtime_error("No matching attached output");
        hr_check(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &dev,
                                   nullptr, &ctx),
                 "D3D11 device");
        DXGI_ADAPTER_DESC1 ad{};
        hr_check(adapter->GetDesc1(&ad), "adapter description");
        LARGE_INTEGER driver{};
        HRESULT drv = adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &driver);
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        EnumDisplaySettingsW(desc.DeviceName, ENUM_CURRENT_SETTINGS, &dm);
        auto r = desc.DesktopCoordinates;
        auto hdr = hexen_hdr::query_monitor_hdr_info(desc.Monitor);
        char name[512]{};
        WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, name, sizeof(name), nullptr, nullptr);
        info = {{"index", index},
                {"outputs", count},
                {"adapter", name},
                {"device", ad.DeviceId},
                {"vendor", ad.VendorId},
                {"luid", {ad.AdapterLuid.HighPart, ad.AdapterLuid.LowPart}},
                {"driver", SUCCEEDED(drv) ? Json({HIWORD(driver.HighPart), LOWORD(driver.HighPart),
                                                  HIWORD(driver.LowPart), LOWORD(driver.LowPart)})
                                          : Json(nullptr)},
                {"desktop", {r.left, r.top, r.right - r.left, r.bottom - r.top}},
                {"refresh_hz", dm.dmDisplayFrequency},
                {"hdr", hdr.hdr_enabled},
                {"hdr_known", hdr.queried_ok},
                {"white_nits", hdr.sdr_white_nits},
                {"bits", hdr.bits_per_color},
                {"color_space", hdr.color_space},
                {"rotation", int(desc.Rotation)}};
        ComPtr<IDXGIOutput3> o3;
        ComPtr<IDXGIOutput4> o4;
        ComPtr<IDXGIOutput6> o6;
        output.As(&o3);
        output.As(&o4);
        output.As(&o6);
        UINT flags = 0;
        info["hardware_composition"] =
            o6 && SUCCEEDED(o6->CheckHardwareCompositionSupport(&flags)) ? Json(flags) : Json(nullptr);
        for (auto f : {bgra, fp}) {
            Json& fmt = info[f == fp ? "fp16" : "bgra8"];
            fmt["overlay_flags"] =
                o3 && SUCCEEDED(o3->CheckOverlaySupport(f, dev.Get(), &flags)) ? Json(flags) : Json(nullptr);
            fmt["color_flags"] =
                o4 && SUCCEEDED(o4->CheckOverlayColorSpaceSupport(f, space(f), dev.Get(), &flags))
                    ? Json(flags)
                    : Json(nullptr);
        }
    }
    Tex texture(int w, int h, DXGI_FORMAT f, UINT bind = 0) {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = w;
        d.Height = h;
        d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
        d.Format = f;
        d.BindFlags = bind;
        if (!bind) {
            d.Usage = D3D11_USAGE_STAGING;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        }
        Tex tex;
        hr_check(dev->CreateTexture2D(&d, nullptr, &tex), "texture");
        return tex;
    }
    Rtv target(Tex& t) {
        Rtv r;
        hr_check(dev->CreateRenderTargetView(t.Get(), nullptr, &r), "RTV");
        return r;
    }
    Query query(D3D11_QUERY type) {
        D3D11_QUERY_DESC d{type, 0};
        Query q;
        hr_check(dev->CreateQuery(&d, &q), "D3D11 query");
        return q;
    }
};

LRESULT CALLBACK window_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_NCHITTEST)
        return HTTRANSPARENT;
    if (msg == WM_MOUSEACTIVATE)
        return MA_NOACTIVATE;
    return DefWindowProcW(h, msg, w, l);
}
void pump() {
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
}
} // namespace
#include "composition_queue.hpp"
namespace {
struct Plane {
    CompositionQueue queue;
    DWORD acquire(DWORD timeout) {
#ifdef HEXEN_PRESENTATION_SDK
        if (queue.manager)
            return queue.acquire(timeout, back, rtv);
#endif
        return WaitForSingleObjectEx(permit, timeout, FALSE);
    }
    HRESULT present(size_t id) {
#ifdef HEXEN_PRESENTATION_SDK
        if (queue.manager)
            return queue.present(id);
#endif
        DXGI_PRESENT_PARAMETERS args{};
        return swap->Present1(1, 0, &args);
    }
    HWND hwnd = nullptr;
    HANDLE permit = nullptr;
    ComPtr<IDXGISwapChain2> swap;
    ComPtr<IDXGISwapChainMedia> media;
    ComPtr<IDCompositionDevice> comp;
    ComPtr<IDCompositionTarget> root;
    ComPtr<IDCompositionVisual> visual;
    Tex back;
    Rtv rtv;
    ~Plane() {
        if (hwnd)
            DestroyWindow(hwnd);
        if (permit)
            CloseHandle(permit);
    }
    void create(Device &d, RECT r, int w, int h, int pad, DXGI_FORMAT fmt, Json &report,
                const std::string &presenter, bool feedback) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = window_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"HexEnDisplayTest";
        if (!RegisterClassW(&wc))
            throw std::runtime_error("RegisterClass");
        hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW |
                                   WS_EX_TOPMOST | WS_EX_TRANSPARENT,
                               wc.lpszClassName, L"HexEn synthetic lighting", WS_POPUP, r.left, r.top,
                               r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
        if (!hwnd)
            throw std::runtime_error("Overlay window");
        ComPtr<IDXGIDevice> dx;
        hr_check(d.dev.As(&dx), "DXGI device");
        hr_check(DCompositionCreateDevice(dx.Get(), IID_PPV_ARGS(&comp)), "DComp");
        ComPtr<IDXGISwapChain1> chain;
        if (presenter == "dxgi" || presenter == "dxgi-opaque") {
            DXGI_SWAP_CHAIN_DESC1 sc{};
            sc.Width = w;
            sc.Height = h + pad;
            sc.Format = fmt;
            sc.SampleDesc.Count = 1;
            sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            sc.BufferCount = 3;
            sc.SwapEffect = feedback ? DXGI_SWAP_EFFECT_FLIP_DISCARD : DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
            sc.Scaling = DXGI_SCALING_STRETCH;
            sc.AlphaMode =
                presenter == "dxgi-opaque" ? DXGI_ALPHA_MODE_IGNORE : DXGI_ALPHA_MODE_PREMULTIPLIED;
            sc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
            hr_check(d.factory->CreateSwapChainForComposition(d.dev.Get(), &sc, nullptr, &chain),
                     "composition swapchain");
            ComPtr<IDXGISwapChain3> color;
            hr_check(chain.As(&color), "color interface");
            hr_check(color->SetColorSpace1(space(fmt)), "swapchain color");
            hr_check(chain.As(&swap), "waitable interface");
            hr_check(swap->SetMaximumFrameLatency(2), "latency");
            permit = swap->GetFrameLatencyWaitableObject();
            if (!permit)
                throw std::runtime_error("Missing admission handle");
            chain.As(&media);
            hr_check(chain->GetBuffer(0, IID_PPV_ARGS(&back)), "swapchain buffer");
            rtv = d.target(back);
        } else {
#ifdef HEXEN_PRESENTATION_SDK
            queue.create(d.dev.Get(), comp.Get(), w, h + pad, fmt, presenter != "shared",
                         presenter == "opaque", report);
#else
            throw std::runtime_error("Rebuild with Presentation.h under results/comp_sdk");
#endif
        }
        hr_check(comp->CreateTargetForHwnd(hwnd, TRUE, &root), "composition target");
        hr_check(comp->CreateVisual(&visual), "visual");
        hr_check(visual->SetContent(chain ? static_cast<IUnknown*>(chain.Get()) : queue.content.Get()), "content");
        float sx = float(r.right - r.left) / w, sy = float(r.bottom - r.top) / h;
        D2D_MATRIX_3X2_F tx{sx, 0, 0, sy, 0, 0};
        hr_check(visual->SetTransform(tx), "plane scale");
        hr_check(root->SetRoot(visual.Get()), "visual tree");
        hr_check(comp->Commit(), "commit");
        if (!SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE))
            throw std::runtime_error("Capture exclusion setup");
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        DWORD affinity = 0;
        if (!SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE) ||
            !GetWindowDisplayAffinity(hwnd, &affinity) || affinity != WDA_EXCLUDEFROMCAPTURE)
            throw std::runtime_error("Capture exclusion not retained");
        report["capture_exclusion_set"] = true;
        report["surface"] = {w, h + pad};
        report["scale"] = {sx, sy};
        report["dpi"] = GetDpiForWindow(hwnd);
    }
};
using hexen::gpu::shaders;
struct Draw {
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Buffer> cb;
    struct Params {
        int sw, sh, w, h, action, hdrMode;
        float white;
        int reserved;
    };
    void init(Device& d) {
        auto compile = [](const char* entry, const char* profile) {
            ComPtr<ID3DBlob> code, err;
            HRESULT hr =
                D3DCompile(shaders, sizeof(shaders) - 1, nullptr, nullptr, nullptr, entry, profile,
                           D3DCOMPILE_IEEE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
            if (FAILED(hr) && err)
                throw std::runtime_error((char*)err->GetBufferPointer());
            hr_check(hr, "compile");
            return code;
        };
        auto v = compile("vs", "vs_5_0"), p = compile("ps", "ps_5_0");
        hr_check(d.dev->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &vs), "VS");
        hr_check(d.dev->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &ps), "PS");
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = sizeof(Params);
        b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        hr_check(d.dev->CreateBuffer(&b, nullptr, &cb), "constant buffer");
    }
    void run(Device& d, Params params, Rtv& r, ID3D11ShaderResourceView* view, int pad = 0) {
        auto c = d.ctx.Get();
        c->UpdateSubresource(cb.Get(), 0, nullptr, &params, 0, 0);
        c->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
        c->OMSetRenderTargets(1, r.GetAddressOf(), nullptr);
        D3D11_VIEWPORT vp{0, 0, float(params.w), float(params.h + pad), 0, 1};
        c->RSSetViewports(1, &vp);
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->VSSetShader(vs.Get(), nullptr, 0);
        c->PSSetShader(ps.Get(), nullptr, 0);
        c->PSSetShaderResources(0, 1, &view);
        c->Draw(3, 0);
        view = nullptr;
        c->PSSetShaderResources(0, 1, &view);
        c->OMSetRenderTargets(0, nullptr, nullptr);
    }
};

// Synthetic immutable edit, matched guide, and a pre-display pixel check.
// No inference, history updates, or capture. Blocking reads are confined to
// this offscreen test, never used by the live timing loop.
using Engine = universal_teacher::UniversalTeacherEngine;
struct Frozen {
    std::vector<float> edit, guide;
    View edits, guides;
    void init(Device& d, bool prepared, bool neutral = false) {
        constexpr int n = 384 * 224;
        if (guide.empty())
            guide.assign(n * 3, .28f);
        edit.resize(n * 3);
        for (int i = 0; i < n; ++i) {
            float delta = neutral ? 0.f : float((i % 384 / 17 + i / 384 / 13) % 9 - 4) / 96.f;
            edit[i * 3] = delta;
            edit[i * 3 + 1] = -.5f * delta;
            edit[i * 3 + 2] = .25f * delta;
        }
        auto upload = [&](const std::vector<float>& v, float gain, View& view) {
            std::vector<__fp16> buf(n * 4);
            for (int i = 0; i < n; ++i)
                for (int k = 0; k < 3; ++k)
                    buf[4 * i + k] = __fp16(v[3 * i + k] * gain);
            auto tex = d.texture(384, 224, fp, D3D11_BIND_SHADER_RESOURCE);
            d.ctx->UpdateSubresource(tex.Get(), 0, nullptr, buf.data(), 384 * 8, 0);
            hr_check(d.dev->CreateShaderResourceView(tex.Get(), nullptr, &view), "grid texture view");
        };
        upload(edit, prepared ? 1.35f : 1.f, edits);
        upload(guide, 1.f, guides);
        ID3D11ShaderResourceView* views[] = {edits.Get(), guides.Get()};
        d.ctx->PSSetShaderResources(1, 2, views);
    }
};

struct Error {
    double sum = 0, worst = 0;
    size_t n = 0, changed = 0;
    void add(float a, float b) {
        if (!std::isfinite(a) || !std::isfinite(b))
            throw std::runtime_error("Nonfinite pixel");
        double v = std::abs(a - b);
        sum += v;
        worst = std::max(worst, v);
        ++n;
        changed += v > 0;
    }
    Json result() const { return {{"n", n}, {"mean", sum / n}, {"max", worst}, {"different", changed}}; }
};

void replay(Device& d, Json& out) {
    constexpr int w = 1280, h = 800;
    Draw draw;
    draw.init(d);
    auto hdr = hexen_hdr::HdrSurfaceParams::from_nits(160);
    returnal_fast::ThreadPool pool(4);
    Engine first(Engine::CompositorCanvasTag{}, 320, 192);
    Engine second(Engine::CompositorCanvasTag{}, 384, 224);
    first.configure(w, h);
    second.configure(w, h);
    std::vector<__fp16> pixels(w * h * 4), cpu(pixels.size());
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            auto p = pixels.data() + 4 * (y * w + x);
            const float v = (x % 39 < 2 || y % 17 < 1) ? 1.5f : float(x % 251) / 512;
            p[0] = __fp16(x < 100 ? -.12f : v);
            p[1] = __fp16(y < 80 ? 6.f : v * .7f);
            p[2] = __fp16(x < 330 && y > 650 ? 0.f : v * .4f);
            p[3] = 1;
        }
    auto base = d.texture(w, h, fp, D3D11_BIND_SHADER_RESOURCE);
    auto c = d.ctx.Get();
    c->UpdateSubresource(base.Get(), 0, nullptr, pixels.data(), w * 8, 0);
    View view;
    hr_check(d.dev->CreateShaderResourceView(base.Get(), nullptr, &view), "test image SRV");
    auto read = [&](int width, int height, int action, int prepared) {
        auto dst = d.texture(width, height, fp, D3D11_BIND_RENDER_TARGET);
        auto target = d.target(dst);
        draw.run(d, {w, h, width, height, action, 1, 2.f, prepared}, target, view.Get());
        auto stage = d.texture(width, height, fp);
        c->CopyResource(stage.Get(), dst.Get());
        std::vector<__fp16> data(width * height * 4);
        D3D11_MAPPED_SUBRESOURCE m{};
        hr_check(c->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &m), "offline verification read");
        for (int y = 0; y < height; ++y)
            memcpy(data.data() + width * 4 * y, (const BYTE*)m.pData + m.RowPitch * y, width * 8);
        c->Unmap(stage.Get(), 0);
        return data;
    };
    if (read(w, h, 0, 0) != pixels)
        throw std::runtime_error("Passthrough mismatch");
    auto signedChart = read(w, h, 3, 0);
    out["chart_fp16"] = signedChart[0] == .125f && signedChart[1] == -.125f && signedChart[3] == 0 &&
                        signedChart[w / 8 * 4] == .625f && signedChart[w / 8 * 4 + 3] == 1;
    out["passthrough_exact"] = true;
    auto source = (const BYTE*)pixels.data();
    Frozen frozen;
    std::vector<float> p1;
    first.downsample_proxy_pair_rgba16f(source, w * 8, p1, second, frozen.guide, .5f, pool);
    for (int arithmetic : {0, 1}) {
        auto proxy = read(384, 416, 1, arithmetic);
        for (int width : {320, 384}) {
            const auto& ref = width == 320 ? p1 : frozen.guide;
            Error err;
            for (size_t i = 0; i < ref.size() / 3; ++i) {
                const size_t address = (i / width + (width == 320 ? 0 : 192)) * 384 + i % width;
                for (int k = 0; k < 3; ++k)
                    err.add(ref[3 * i + k], proxy[4 * address + k]);
            }
            out[arithmetic ? "rounded_proxy" : "proxy"][std::to_string(width)] = err.result();
        }
    }
    overlay_extras::OverlayPostView post{};
    post.surface_lock = 1;
    for (int style = 0; style < 3; ++style) {
        const bool neutral = style == 0, prepared = style == 2;
        frozen.init(d, prepared, neutral);
        second.compose_edit_rgba16f(frozen.edit, frozen.guide, source, w * 8, (BYTE*)cpu.data(), w * 8, 255.f,
                                    1.35f, true, 0, 0, hdr, pool, 0, &post);
        auto full = read(w, h, 7, prepared), plane = read(w, h, 8, prepared);
        Error direct, protected_err, encoded, identity;
        for (size_t i = 0; i < pixels.size(); ++i) {
            if ((i & 3) == 3) {
                if (full[i] != 1 || plane[i] != 0)
                    throw std::runtime_error("Invalid output alpha");
                continue;
            }
            float original = pixels[i], reference = cpu[i];
            direct.add(full[i], reference);
            protected_err.add(original + float(plane[i]), reference);
            // Oryon protected encoding loses one FP16 rounding step at most.
            encoded.add(original + float(__fp16(reference - original)), reference);
            if (neutral)
                identity.add(original, full[i]);
        }
        if (neutral && (identity.changed || protected_err.changed || direct.changed))
            throw std::runtime_error("Zero-edit identity mismatch");
        out[neutral    ? "neutral"
            : prepared ? "prepared"
                       : "raw"] = {{"direct", direct.result()},
                                   {"signed_before_scanout", protected_err.result()},
                                   {"cpu_signed", encoded.result()}};
    }
    // A 12-pixel translation models two refreshes at six pixels per refresh.
    // Compare pure pans against the same pans with a new foreground patch.
    HybridStats stats;
    LiveHybrid live(d.dev.Get(), c, stats, false);
    live.configure(w, h, 0, 0, 0, 0, 1, 2);
    auto output = d.texture(w, h + 2, fp, D3D11_BIND_RENDER_TARGET);
    auto mapped = d.texture(w, h + 2, fp);
    universal_teacher::PublishedEffect effect;
    effect.proxy = frozen.guide;
    effect.edit = frozen.edit;
    struct Match {
        int dx, dy;
        float sub_dx, sub_dy, weight;
        bool accept;
        const universal_teacher::LocalMotion* motion;
        bool identity_match = false;
    };
    auto render = [&](const std::vector<__fp16>& src, Match& match, int lag=0, bool hold=false) {
        c->UpdateSubresource(base.Get(), 0, nullptr, src.data(), w * 8, 0);
        const double capture=hold ? live.last+1 : std::max(now_ms(),live.last+1);
        if (!hold) effect.capture_ms=capture;
        live.sample(base.Get(),capture,0);
        // Offline only. Synchronize the input using a blocking read of the
        // diagnostic target. The live player never uses this wait.
        c->CopyResource(mapped.Get(), output.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        hr_check(c->Map(mapped.Get(), 0, D3D11_MAP_READ, 0, &m), "diagnostic fence");
        c->Unmap(mapped.Get(), 0);
        if (!live.poll(first, second, pool))
            throw std::runtime_error("No completed proxy");
        // Force one missed readback. Alignment sees the old guide while the
        // GPU sees the new image. Both arms have identical CPU-side data.
        if (lag) {
            live.second=frozen.guide;
            live.last-=16;
            live.stable_since=live.last;
            live.uploaded=0;
        }
        live.finish(output.Get(), &effect, match, 1.35f, 1, true, false, capture, 16,0,lag==2);
        c->CopyResource(mapped.Get(), output.Get());
        hr_check(c->Map(mapped.Get(), 0, D3D11_MAP_READ, 0, &m), "diagnostic output");
        std::vector<__fp16> result(src.size());
        for (int y = 0; y < h; ++y)
            memcpy(result.data() + y * w * 4, (const BYTE*)m.pData + y * m.RowPitch, w * 8);
        c->Unmap(mapped.Get(), 0);
        return result;
    };
    Match none{0, 0, 0, 0, 1, false, nullptr};
    if (render(pixels, none) != pixels)
        throw std::runtime_error("Unedited hybrid mismatch");
    std::vector<float> cut(frozen.guide.size(), 1.f);
    int cutX = 0, cutY = 0;
    if (hexen::RegionGuard::recover(frozen.guide.data(), cut.data(), 384, 224, cutX, cutY))
        throw std::runtime_error("Full scene cut incorrectly recovered");
    auto motion_trial = [&](int shift, bool patch, int vertical = 0) {
        auto revealed = [=](int x, int y) {
            return x + shift < 0 || x + shift >= w || y + vertical < 0 || y + vertical >= h ||
                   (patch && x >= 440 && x < 620 && y > 120 && y < 680);
        };
        auto origin = [=](int x, int y) {
            return 4 * (std::clamp(y + vertical, 0, h - 1) * w + std::clamp(x + shift, 0, w - 1));
        };
        auto moved = pixels;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                auto k = 4 * (y * w + x);
                auto src = origin(x, y);
                std::copy_n(pixels.data() + src, 4, moved.data() + k);
                if (revealed(x, y)) {
                    moved[k] = .05f;
                    moved[k + 1] = .5f;
                    moved[k + 2] = 1.25f;
                }
            }
        std::vector<__fp16> fresh(cpu.size());
        second.compose_edit_rgba16f(frozen.edit, frozen.guide, (const BYTE*)moved.data(), w * 8,
                                    (BYTE*)fresh.data(), w * 8, 255.f, 1.35f, true, 0, 0, hdr, pool, 0, &post,
                                    true, nullptr, -float(shift) * 358.f / w, -float(vertical) * 224.f / h);
        // Run the player's matcher separately. None of the known shift or mask
        // is passed to it. The synthetic reference above remains unchanged.
        std::vector<float> current;
        second.downsample_proxy_rgba16f((const BYTE*)moved.data(), w * 8, current, .5f, pool);
        int dx = 0, dy = 0;
        float sub_x = 0, sub_y = 0, weight = 1;
        bool recovered = false;
        bool accept = second.align_display(frozen.guide, current, dx, dy, true, pan::Mode::Guarded, &recovered,
                                           &weight, &sub_x, &sub_y);
        universal_teacher::LocalMotion field;
        bool local = accept && field.build(frozen.guide, frozen.edit, current, 384, 224, dx, dy, pool);
        std::vector<__fp16> estimated(cpu.size());
        second.compose_edit_rgba16f(frozen.edit, frozen.guide, (const BYTE*)moved.data(), w * 8,
                                    (BYTE*)estimated.data(), w * 8, 255.f * weight, 1.35f, true, dx, dy, hdr,
                                    pool, 0, &post, accept, local ? &field : nullptr, sub_x, sub_y);
        Match guarded{dx, dy, sub_x, sub_y, weight, accept, local ? &field : nullptr};
        bool refined = accept && hexen::RegionGuard::refine(frozen.guide.data(), current.data(), 384, 224,
                                                            guarded.dx, guarded.dy);
        if (refined || (!accept && hexen::RegionGuard::recover(frozen.guide.data(), current.data(), 384, 224,
                                                                guarded.dx, guarded.dy))) {
            bool recoveredLocal = field.build(frozen.guide, frozen.edit, current, 384, 224, guarded.dx, guarded.dy, pool);
            guarded = {guarded.dx, guarded.dy, 0, 0, refined ? weight : 1.f, true, recoveredLocal ? &field : nullptr};
        }
        if (guarded.accept && (guarded.dx || guarded.dy))
            hexen::RegionGuard::phase(frozen.guide.data(), current.data(), 384, 224, guarded.dx, guarded.dy,
                                      guarded.sub_dx, guarded.sub_dy);
        auto actual = render(moved, guarded);
        if (shift==12 && patch) {
            // Poison only invalid edits, leaving guides and visibility intact.
            // Even a fractional boundary sample must render identically.
            Match edge=guarded;
            edge.motion=nullptr;
            edge.sub_dx=.4f;
            // A held key must also follow a change in visibility.
            Match zero{0,0,0,0,1,true,nullptr};
            auto stationary=render(pixels,zero);
            auto held=render(moved,edge,0,true);
            if (!edge.accept || render(pixels,zero,0,true)!=stationary)
                throw std::runtime_error("Hybrid held key retained the wrong mask");
            auto clean=render(moved,edge);
            if(held!=clean) throw std::runtime_error("Hybrid held key mismatch");
            out["held_visibility_exact"]=true;
            if (!edge.accept || live.guard.cleared==0)
                throw std::runtime_error("Missing mixed visibility in edge trial");
            for (int i=0;i<384*224;++i)
                if (!live.guard.valid(i)) {
                    effect.edit[3*i]=1;
                    effect.edit[3*i+1]=-1;
                    effect.edit[3*i+2]=1;
                }
            live.uploaded=0;
            if (render(moved,edge)!=clean || !edge.accept)
                throw std::runtime_error("Rejected lighting bled across a fractional edge");
            out["invalid_edit_isolation"]=live.guard.cleared;
            effect.edit=frozen.edit;
        }
        Match prior{0,0,0,0,1,true,nullptr};
        auto lagged=render(moved,prior,1);
        auto corrected=render(moved,prior,2);
        Error delayed, residual, held, warped, masked, clear, estimate, invalidRegion, guardedErr, guardedInvalid;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const bool invalid = revealed(x, y);
                for (int k = 0; k < 3; ++k) {
                    auto i = 4 * (y * w + x) + k;
                    auto j = origin(x, y) + k;
                    float ref = invalid ? moved[i] : fresh[i];
                    estimate.add(estimated[i], ref);
                    delayed.add(lagged[i],ref);
                    residual.add(corrected[i],ref);
                    guardedErr.add(actual[i], ref);
                    if (invalid)
                        guardedInvalid.add(actual[i], ref);
                    if (invalid)
                        invalidRegion.add(estimated[i], ref);
                    float projected = float(moved[i]) + float(__fp16(cpu[j] - pixels[j]));
                    held.add(float(moved[i]) + float(__fp16(cpu[i] - pixels[i])), ref);
                    warped.add(projected, ref);
                    masked.add(invalid ? float(moved[i]) : projected, ref);
                    clear.add(moved[i], ref);
                }
            }
        return Json{{"shift_pixels", shift},
                    {"vertical_pixels", vertical},
                    {"new_patch", patch},
                    {"delayed",delayed.result()},
                    {"refined_delayed",residual.result()},
                    {"held", held.result()},
                    {"oracle_warp", warped.result()},
                    {"oracle_warp_and_clear", masked.result()},
                    {"clear_all", clear.result()},
                    {"matched", estimate.result()},
                    {"regional", guardedErr.result()},
                    {"regional_invalid", guardedInvalid.result()},
                    {"regional_accepted", guarded.accept},
                    {"refined", refined},
                    {"regional_offset", {guarded.dx, guarded.dy}},
                    {"phase", {guarded.sub_dx, guarded.sub_dy}},
                    {"matched_invalid_region", invalidRegion.result()},
                    {"accepted", accept},
                    {"local", local},
                    {"grid_offset", {accept ? dx + sub_x : 0, accept ? dy + sub_y : 0}},
                    {"weight", weight}};
    };
    for (int shift : {3, 6, 12, 24})
        for (bool patch : {false, true}) {
            auto trial = motion_trial(shift, patch);
            if (shift == 12 && patch)
                out["known_motion"] = trial;
            out["pan_trials"].push_back(trial);
        }
    // Keep the original four cases comparable with the earlier report.
    for (auto [x,y] : {std::pair{0,0}, {-2,0}, {-5,0}, {-11,0}, {-22,0}, {0,-7}, {0,11}, {9,-4}, {-15,8}})
        out["extra_pans"].push_back(motion_trial(x,false,y));
}

struct Read {
    Tex staging;
    Query ready;
    bool pending = false;
    size_t id = 0;
    int64_t submitted = 0;
    double source = 0, callback = 0;
    int64_t arrival = 0;
    bool take(Device& d, Json& rows, bool marker) {
        if (!pending)
            return false;
        auto c = d.ctx.Get();
        const auto flags = D3D11_ASYNC_GETDATA_DONOTFLUSH;
        auto hr = c->GetData(ready.Get(), nullptr, 0, flags);
        hr_check(hr, "readiness");
        if (hr == S_FALSE)
            return false;
        D3D11_MAPPED_SUBRESOURCE m{};
        hr = c->Map(staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
            return false;
        hr_check(hr, "nonblocking Map");
        int64_t done = tick();
        int frame = -1;
        if (marker) {
            D3D11_TEXTURE2D_DESC desc{};
            staging->GetDesc(&desc);
            frame = 0;
            for (int k = 0; k < 16; ++k) {
                auto i = (4 * k + 2) * 4;
                bool high = desc.Format == fp ? static_cast<const __fp16*>(m.pData)[i] > .25f
                                              : static_cast<const BYTE*>(m.pData)[i] > 127;
                if (high)
                    frame |= 1 << k;
            }
        }
        c->Unmap(staging.Get(), 0);
        rows.push_back({id, submitted, done, frame});
        pending = false;
        return true;
    }
};
// Synthetic CPU control for frozen HDR edits. Keep at most three copies in
// flight, mapping only a completed slot. This does not emulate r12's scheduler.
struct CpuControl {
    Engine canvas{Engine::CompositorCanvasTag{}, 384, 224};
    returnal_fast::ThreadPool pool{4};
    std::vector<__fp16> pixels;
    int w, h;
    CpuControl(int width, int height, int pad)
        : pixels(size_t(width) * (height + pad) * 4), w(width), h(height) {
        canvas.configure(w, h);
    }
    bool consume(Device& d, Read& slot, Frozen& frozen, Plane& plane, bool signed_output, float white,
                 Json& reads) {
        auto c = d.ctx.Get();
        D3D11_MAPPED_SUBRESOURCE m{};
        auto hr = c->Map(slot.staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
            return false;
        hr_check(hr, "CPU reference map");
        auto mapped = tick();
        overlay_extras::OverlayPostView post{};
        post.surface_lock = 1;
        canvas.compose_edit_rgba16f(frozen.edit, frozen.guide, (const BYTE*)m.pData, m.RowPitch,
                                    (BYTE*)pixels.data(), w * 8, 255, 1.35f, true, 0, 0,
                                    hexen_hdr::HdrSurfaceParams::from_nits(white * 80.f), pool, 0, &post);
        if (signed_output)
            pool.parallel_for([&](int lane, int lanes) {
                for (int y = h * lane / lanes; y < h * (lane + 1) / lanes; ++y) {
                    auto base = (const __fp16*)((const BYTE*)m.pData + y * m.RowPitch);
                    auto p = pixels.data() + y * w * 4;
                    for (int j = 0; j < 4 * w; j += 8) {
                        auto diff = vsubq_f16(vld1q_f16(p + j), vld1q_f16(base + j));
                        diff = vsetq_lane_f16(0, diff, 3);
                        vst1q_f16(p + j, vsetq_lane_f16(0, diff, 7));
                    }
                }
            });
        c->Unmap(slot.staging.Get(), 0);
        slot.pending = false;
        reads.push_back({slot.id, slot.submitted, mapped, -1});
        c->UpdateSubresource(plane.back.Get(), 0, nullptr, pixels.data(), w * 8, 0);
        return true;
    }
};
struct Gpu {
    Query disjoint, begin, end;
    bool pending = false;
    size_t id = 0;
    void init(Device& d) {
        disjoint = d.query(D3D11_QUERY_TIMESTAMP_DISJOINT);
        begin = d.query(D3D11_QUERY_TIMESTAMP);
        end = d.query(D3D11_QUERY_TIMESTAMP);
    }
    void take(Device& d, Json& rows) {
        if (!pending)
            return;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT f{};
        UINT64 a = 0, b = 0;
        auto fetch = [&](Query& q, auto& v) {
            auto hr = d.ctx->GetData(q.Get(), &v, sizeof(v), D3D11_ASYNC_GETDATA_DONOTFLUSH);
            hr_check(hr, "GPU timestamps");
            return hr == S_OK;
        };
        if (!fetch(disjoint, f) || !fetch(begin, a) || !fetch(end, b))
            return;
        pending = false;
        rows.push_back(
            {id, (!f.Disjoint && f.Frequency && b >= a) ? Json(1000. * (b - a) / f.Frequency) : Json(nullptr)});
    }
};
// Feedback diagnostic only. The source card is gray here, the output has a
// magenta patch. Keep one classification per sample, never the pixel values.
struct FeedbackTest {
    WgcCapture monitor;
    ComPtr<ID3D11DeviceContext1> context;
    Tex pixels;
    Query ready;
    bool pending=false, have_monitor=false;
    size_t dropped=0;
    int checks=0, output=0, clean=0, leaked=0, desktop=0, excluded=0, echoed=0;
    void begin(Device& d, bool desktop_probe) {
        hr_check(d.ctx.As(&context),"feedback context");
        pixels=d.texture(3,1,fp);
        ready=d.query(D3D11_QUERY_EVENT);
        if (desktop_probe) {
            monitor.attach_device(d.dev.Get());
            monitor.start_target(nullptr,d.desc.Monitor,false,true);
            if (!monitor.is_hdr_f16) throw std::runtime_error("Monitor HDR unavailable");
        }
    }
    void mark(Plane& plane, Tex& src, bool sample) {
        const float ink[]={1.f,0.f,1.f,1.f};
        D3D11_RECT rect{16,16,48,48};
        context->ClearView(plane.rtv.Get(),ink,&rect,1);
        poll();
        if (!sample || pending) return;
        const D3D11_BOX box{32,32,0,33,33,1};
        auto c=context.Get();
        c->CopySubresourceRegion(pixels.Get(),0,0,0,0,src.Get(),0,&box);
        c->CopySubresourceRegion(pixels.Get(),0,1,0,0,plane.back.Get(),0,&box);
        auto frame=monitor.drain_latest(dropped);
        if (frame) {
            ComPtr<DirectX::Direct3D11::IDirect3DSurface> surf;
            hr_check(frame->get_Surface(&surf),"monitor probe");
            ComPtr<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
            hr_check(surf.As(&access),"monitor access");
            Tex image;
            hr_check(access->GetInterface(IID_PPV_ARGS(&image)),"monitor texture");
            c->CopySubresourceRegion(pixels.Get(),0,2,0,0,image.Get(),0,&box);
        }
        c->End(ready.Get());
        pending=true;
        have_monitor=bool(frame);
        if (frame) close_winrt(frame);
    }
    void poll() {
        if (!pending) return;
        auto c=context.Get();
        auto status=c->GetData(ready.Get(),nullptr,0,D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (status==S_FALSE) return;
        hr_check(status,"feedback event");
        D3D11_MAPPED_SUBRESOURCE m{};
        status=c->Map(pixels.Get(),0,D3D11_MAP_READ,D3D11_MAP_FLAG_DO_NOT_WAIT,&m);
        if (status==DXGI_ERROR_WAS_STILL_DRAWING) return;
        hr_check(status,"feedback read");
        auto p=static_cast<const __fp16*>(m.pData);
        auto gray=[](const __fp16* v) {
            return std::abs(float(v[0])-.5f)<.04f && std::abs(float(v[1])-.5f)<.04f &&
                   std::abs(float(v[2])-.5f)<.04f;
        };
        auto magenta=[](const __fp16* v) { return v[0]>.8f && v[1]<.15f && v[2]>.8f; };
        ++checks;
        output+=magenta(p+4);
        clean+=gray(p);
        leaked+=magenta(p);
        if (have_monitor) {
            ++desktop;
            excluded+=gray(p+8);
            echoed+=magenta(p+8);
        }
        c->Unmap(pixels.Get(),0);
        pending=false;
    }
    Json report() const {
        return {{"samples",checks},{"output_marker",output},{"window_source",clean},{"window_feedback",leaked},
                {"monitor_samples",desktop},{"monitor_source",excluded},{"monitor_feedback",echoed}};
    }
};

void bench(Device& d, HWND target, const std::string& arm, int seconds, bool hdr, int grid, int pad, int rate,
           bool measure, bool trace, int display_rate, const std::string& presenter, Json& result) {
    wchar_t name[128]{};
    GetWindowTextW(target, name, 128);
    RECT r{};
    if (wcscmp(name, L"HexEn DX11 capture test") || !GetWindowRect(target, &r) ||
        MonitorFromWindow(target, MONITOR_DEFAULTTONULL) != d.desc.Monitor)
        throw std::runtime_error("Expected synthetic window on selected output");
    const int w = r.right - r.left, h = r.bottom - r.top;
    const auto fmt = hdr ? fp : bgra;
    const bool off = arm == "game", passive = arm == "capture", copy = arm == "copy";
    const bool output_marker = arm == "output-marker";
    const bool marker = arm == "marker" || arm == "lighting-marker" || arm == "hybrid-marker" || output_marker;
    const bool full = arm == "full", small = arm == "proxy" || arm == "rounded";
    const bool cpu = arm == "cpu" || arm == "cpu-light";
    const bool feedback = arm=="feedback" || arm=="feedback-monitor";
    const bool direct = arm == "hybrid" || arm == "hybrid-marker" || output_marker || feedback;
    const bool rebuild = direct || arm == "lighting" || arm == "prepared" || arm == "lighting-marker";
    const bool visible = !off && !passive;
    result["presenter"] = presenter;
    if (presenter != "dxgi" && presenter != "dxgi-opaque" &&
        (cpu || !visible || (presenter != "shared" && presenter != "displayable" && presenter != "opaque")))
        throw std::runtime_error("Invalid presentation control");
    const int chart = arm == "clear"     ? 2
                      : arm == "signed"  ? 3
                      : arm == "epsilon" ? 4
                      : arm == "approx"  ? 5
                      : arm == "rgba"    ? 6
                                         : 0;
    if (!(chart || off || passive || copy || full || small || marker || rebuild || cpu || arm == "shader"))
        throw std::runtime_error("Unknown arm");
    if ((presenter == "opaque" || presenter == "dxgi-opaque") && (chart || (rebuild && !direct) || cpu))
        throw std::runtime_error("Opaque mode requires a full image");
    if ((!chart && grid) || (pad && grid) || ((rebuild || cpu || (chart >= 3 && chart <= 5)) && !hdr) ||
        (cpu && (w % 2 || measure)))
        throw std::runtime_error("Incompatible plane configuration");
    int pw = grid ? grid : w, ph = grid == 640 ? 360 : grid ? ((grid * 9 / 16 + 31) / 32 * 32) : h;
    const float white = hdr ? float(d.info.at("white_nits").get<double>() / 80.) : 1.f;
    result["source_size"] = {w, h};
    result["arm"] = arm;
    result["format"] = hdr ? "fp16" : "bgra8";
    result["qpc_frequency"] = hz;
    result["route"] = "unknown";
    result["post_blend"] = "unverified";
    result["media"] = Json::array();
    auto& frames = result["frames"] = Json::array();
    auto& reads = result["reads"] = Json::array();
    auto& gpu = result["gpu"] = Json::array();
    WgcCapture cap;
    if (!off) {
        cap.trace = true;
        cap.fast_interval = true;
        cap.attach_device(d.dev.Get());
        cap.start_target(target, nullptr, false, hdr);
        if (cap.is_hdr_f16 != hdr)
            throw std::runtime_error("WGC format fallback");
    }
    Plane plane;
    FeedbackTest check;
    if (feedback) {
        if (measure || !hdr || r.left!=d.desc.DesktopCoordinates.left || r.top!=d.desc.DesktopCoordinates.top)
            throw std::runtime_error("Feedback check requires anchored HDR fixture without GPU timing");
        check.begin(d,arm=="feedback-monitor");
    }
    Draw draw;
    Frozen frozen;
    std::unique_ptr<CpuControl> reference;
    Tex atlas, owned, proxy;
    View owned_view;
    Rtv proxy_rtv;
    if (visible) {
        plane.create(d, r, pw, ph, pad, fmt, result, presenter, feedback);
        if (!copy && !cpu)
            draw.init(d);
        if (rebuild || cpu)
            frozen.init(d, arm == "prepared");
        if (cpu)
            reference = std::make_unique<CpuControl>(w, h, pad);
        if (chart) {
            atlas = d.texture(pw, ph + pad, fmt, D3D11_BIND_RENDER_TARGET);
            auto a = d.target(atlas);
            draw.run(d, {w, h, pw, ph, chart, hdr, white, 0}, a, nullptr, pad);
        }
        if (small) {
            proxy = d.texture(384, 416, fp, D3D11_BIND_RENDER_TARGET);
            proxy_rtv = d.target(proxy);
        }
    }
    std::array<Read, 3> ring{};
    if (small || full || marker || cpu)
        for (auto& slot : ring) {
            slot.staging = d.texture(marker  ? 64
                                     : small ? 384
                                             : w,
                                     marker  ? 1
                                     : small ? 416
                                             : h,
                                     small ? fp : fmt);
            slot.ready = d.query(D3D11_QUERY_EVENT);
        }
    std::array<Gpu, 12> timer{};
    if (measure && visible)
        for (auto& t : timer)
            t.init(d);
    int misses = 0, timeout = 0, skips = 0, occluded = 0, copied = 0;
    size_t dropped = 0, id = 0;
    auto c = d.ctx.Get();
    // Keep both PIDs alive across identical warm-up and PresentMon drain windows.
    const auto lo = tick() + hz, hi = lo + hz * seconds;
    result["qpc_window"] = {lo, hi};
    int64_t due = 0;
    bool admitted = false;
    // Service frame batches can trail the overlay process by >2 seconds.
    while (tick() < hi + (trace ? 3 : 1) * hz) {
        pump();
        if (!IsWindow(target) || IsIconic(target) || !d.factory->IsCurrent())
            throw std::runtime_error("Source or display changed");
        if (off) {
            Sleep(5);
            continue;
        }
        if (!cpu)
            for (auto& q : ring)
                q.take(d, reads, marker);
        for (auto& t : timer)
            t.take(d, gpu);
        if (visible && !chart && !admitted) {
            auto status = plane.acquire(50);
            if (status == WAIT_TIMEOUT) {
                ++timeout;
                continue;
            }
            if (status != WAIT_OBJECT_0)
                throw std::runtime_error("admission failed");
            admitted = true;
        }
        if (WaitForSingleObject(cap.signal->handle, 20) != WAIT_OBJECT_0) {
            ++misses;
            continue;
        }
        if (cap.signal->closed)
            throw std::runtime_error("Capture closed");
        auto callback = cap.signal->latest.load();
        double source = 0;
        auto frame = cap.drain_latest(dropped, nullptr, &source);
        if (!frame)
            continue;
        auto arrival = tick();
        ABI::Windows::Graphics::SizeInt32 sz{};
        hr_check(frame->get_ContentSize(&sz), "source size");
        if (sz.Width != w || sz.Height != h)
            throw std::runtime_error("WGC dimensions changed");
        ++id;
        size_t displayed_id = id;
        auto log = [&](int64_t begin, int64_t end, bool ok) {
            frames.push_back({displayed_id, source, callback, arrival, begin, end, ok});
        };
        if (passive || (chart && arrival < due) || (display_rate && !chart && arrival + hz / 1000 < due)) {
            close_winrt(frame);
            log(0, 0, false);
            continue;
        }
        if (display_rate && !chart) {
            const auto step = hz / display_rate;
            due = due ? due + step : arrival + step;
            if (due <= arrival)
                due = arrival + step;
        }
        if (chart) {
            close_winrt(frame);
            if (plane.acquire(0) != WAIT_OBJECT_0) {
                ++skips;
                log(0, 0, false);
                continue;
            }
            due = due ? due + hz / rate : arrival + hz / rate;
            if (due <= arrival)
                due = arrival + hz / rate;
        }
        Tex src;
        View view;
        if (!chart) {
            ComPtr<DirectX::Direct3D11::IDirect3DSurface> surf;
            hr_check(frame->get_Surface(&surf), "surface");
            ComPtr<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
            hr_check(surf.As(&access), "surface access");
            hr_check(access->GetInterface(IID_PPV_ARGS(&src)), "source texture");
            D3D11_TEXTURE2D_DESC sd{};
            src->GetDesc(&sd);
            if (sd.Format != fmt || sd.Width != UINT(w) || sd.Height != UINT(h))
                throw std::runtime_error("Incompatible WGC resource");
            if (!copy && !cpu && !(sd.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
                if (!owned) {
                    owned = d.texture(w, h, fmt, D3D11_BIND_SHADER_RESOURCE);
                    hr_check(d.dev->CreateShaderResourceView(owned.Get(), nullptr, &owned_view), "owned SRV");
                }
                view = owned_view;
            } else if (!copy && !cpu) {
                hr_check(d.dev->CreateShaderResourceView(src.Get(), nullptr, &view), "WGC SRV");
            }
        }
        Gpu& q = timer[id % timer.size()];
        const bool sample = measure && !q.pending;
        if (sample) {
            q.id = id;
            c->Begin(q.disjoint.Get());
            c->End(q.begin.Get());
        }
        if (chart)
            c->CopyResource(plane.back.Get(), atlas.Get());
        else if (cpu) {
            Read* latest = nullptr;
            Read* free = nullptr;
            for (auto& slot : ring) {
                if (!slot.pending) {
                    free = &slot;
                    continue;
                }
                auto status = c->GetData(slot.ready.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
                hr_check(status, "CPU staging readiness");
                if (status == S_OK && (!latest || slot.id > latest->id))
                    latest = &slot;
            }
            if (free) {
                free->submitted = tick();
                free->id = id;
                free->source = source;
                free->arrival = arrival;
                free->callback = callback;
                c->CopyResource(free->staging.Get(), src.Get());
                c->End(free->ready.Get());
                free->pending = true;
            } else
                ++skips;
            src.Reset();
            close_winrt(frame);
            // Present a transparent bootstrap frame so the first staging copy
            // can leave the immediate context without an explicit Flush.
            if (!latest && id == 1) {
                const float zero[4]{};
                c->ClearRenderTargetView(plane.rtv.Get(), zero);
                hr_check(plane.swap->Present(1, 0), "CPU bootstrap");
                admitted = false;
                continue;
            }
            if (!latest || !reference->consume(d, *latest, frozen, plane, arm == "cpu-light", white, reads))
                continue;
            for (auto& slot : ring)
                if (slot.pending && slot.id < latest->id) {
                    slot.pending = false;
                    ++skips;
                }
            displayed_id = latest->id;
            source = latest->source;
            callback = latest->callback;
            arrival = latest->arrival;
        } else {
            if (owned) {
                c->CopyResource(owned.Get(), src.Get());
                ++copied;
            }
            if (pad) {
                float clear[4]{};
                c->ClearRenderTargetView(plane.rtv.Get(), clear);
            }
            if (copy)
                c->CopySubresourceRegion(plane.back.Get(), 0, 0, 0, 0, src.Get(), 0, nullptr);
            else
                draw.run(d, {w, h, w, h, rebuild ? (direct ? 7 : 8) : 0, hdr, white, arm == "prepared"},
                         plane.rtv, view.Get());
            if (feedback) check.mark(plane,src,arrival>=lo && arrival<hi && id%5==0);
            if (small || full || marker) {
                auto it = std::find_if(ring.begin(), ring.end(), [](const auto& x) { return !x.pending; });
                if (it == ring.end())
                    ++skips;
                else {
                    it->submitted = tick();
                    if (small)
                        draw.run(d, {w, h, 384, 416, 1, hdr, white, arm == "rounded"}, proxy_rtv, view.Get());
                    if (marker) {
                        D3D11_BOX box{0, UINT(h - 2), 0, 64, UINT(h - 1), 1};
                        // For the full-image path verify the final rendered
                        // buffer, including the case where it covers the game.
                        auto marked = output_marker ? plane.back.Get() : src.Get();
                        c->CopySubresourceRegion(it->staging.Get(), 0, 0, 0, 0, marked, 0, &box);
                    } else
                        c->CopyResource(it->staging.Get(), small ? proxy.Get() : src.Get());
                    c->End(it->ready.Get());
                    it->pending = true;
                    it->id = id;
                }
            }
            view.Reset();
            src.Reset();
            close_winrt(frame);
        }
        if (sample) {
            c->End(q.end.Get());
            c->End(q.disjoint.Get());
            q.pending = true;
        }
        auto begin = tick();
        HRESULT hr = plane.present(displayed_id);
        auto end = tick();
        hr_check(hr, "present");
        admitted = false;
        if (hr != S_OK)
            ++occluded;
        log(begin, end, hr == S_OK);
        if (plane.media) {
            DXGI_FRAME_STATISTICS_MEDIA stat{};
            auto ret = plane.media->GetFrameStatisticsMedia(&stat);
            result["media"].push_back({displayed_id, int(ret), stat.PresentCount, int(stat.CompositionMode),
                                       stat.SyncQPCTime.QuadPart});
        }
    }
#ifdef HEXEN_PRESENTATION_SDK
    plane.queue.drain();
#endif
    if (visible)
        ShowWindow(plane.hwnd, SW_HIDE);
    result["timeouts"] = timeout;
    if (feedback) {
        check.poll();
        result["feedback"]=check.report();
        if (check.pending || check.checks<5 || check.output!=check.checks || check.clean!=check.checks || check.leaked ||
            (arm=="feedback-monitor" && (check.desktop<5 || check.echoed || check.excluded!=check.desktop)))
            throw std::runtime_error("Missing source or output feedback detected");
    }
    result["capture_timeouts"] = misses;
    result["skips"] = skips;
    result["occluded"] = occluded;
    result["gpu_local_copies"] = copied;
    result["wgc_drained"] = dropped;
    if (timeout || occluded || (!off && !id))
        throw std::runtime_error("Insufficient or interrupted presentation");
}
} // namespace
int wmain(int argc, wchar_t** argv) {
    Json out;
    try {
        if (argc != 2 && argc != 12 && argc != 13 && !(argc == 3 && !wcscmp(argv[2], L"replay")))
            return 2;
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        hr_check(RoInitialize(RO_INIT_MULTITHREADED), "WinRT");
        Device d(_wtoi(argv[1]));
        out["output"] = d.info;
        if (argc == 3)
            replay(d, out["verification"]);
        if (argc > 3) {
            int seconds = _wtoi(argv[4]), grid = _wtoi(argv[6]), pad = _wtoi(argv[7]), rate = _wtoi(argv[8]);
            if (seconds < 1 || seconds > 60 || grid < 0 || grid > 960 || (pad != 0 && pad != 2) || rate < 1 ||
                rate > 360 || _wtoi(argv[11]) < 0 || _wtoi(argv[11]) > 360)
                throw std::runtime_error("Invalid bounds");
            std::wstring arm(argv[3]);
            std::wstring presenter(argc==13 ? argv[12] : L"dxgi");
            bench(d, (HWND)(uintptr_t)_wcstoui64(argv[2], nullptr, 10), std::string(arm.begin(), arm.end()),
                  seconds, _wtoi(argv[5]), grid, pad, rate, _wtoi(argv[9]), _wtoi(argv[10]), _wtoi(argv[11]),
                  std::string(presenter.begin(),presenter.end()),out);
        }
        out["status"] = "ok";
    } catch (const std::exception& e) {
        out["status"] = "unavailable";
        out["reason"] = e.what();
    }
    std::cout << out.dump() << std::endl;
    return out["status"] == "ok" ? 0 : 1;
}
