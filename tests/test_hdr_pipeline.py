"""Native ARM64 C++ regression & live D3D11/DirectComposition HDR pipeline test."""

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from nrprobe.runtime import is_arm_windows
from scripts import run_universal_overlay as overlay

ROOT = Path(__file__).resolve().parents[1]

CPP_SOURCE = r"""
#define HEXEN_HDR_WIN32_QUERY 1
#include "hdr_pipeline.hpp"
#include "overlay_post_view.hpp"
#include "universal_teacher_engine.hpp"

#include <d3d11.h>
#include <dxgi1_6.h>
#include <dcomp.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>

using Microsoft::WRL::ComPtr;

static void check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        std::exit(1);
    }
}

static uint16_t f16_bits(__fp16 v) {
    uint16_t u = 0;
    std::memcpy(&u, &v, 2);
    return u;
}

static void test_identity_and_wcg() {
    const auto hdr = hexen_hdr::HdrSurfaceParams::from_nits(240.0f);
    // Cover black, midtones, SDR white (3.0 = 240 nits), 1,000 nits (12.5), 4,000 nits (50.0),
    // 10,000 nits (125.0), and negative Rec.2020 wide-gamut primaries!
    const float samples[8][3] = {
        {0.0f,    0.0f,    0.0f},
        {0.18f,   0.35f,   0.62f},
        {3.0f,    3.0f,    3.0f},
        {12.5f,   6.0f,    2.0f},
        {50.0f,   40.0f,   25.0f},
        {125.0f,  100.0f,  80.0f},
        {-0.25f,  2.40f,   -0.12f},
        {-1.50f,  15.0f,   -0.50f},
    };

    // 1. Scalar 0-ULP identity
    for (int i = 0; i < 8; ++i) {
        const float Lr = samples[i][0], Lg = samples[i][1], Lb = samples[i][2];
        const float pr = hexen_hdr::scrgb_to_perceptual_01(Lr, hdr.inv_white_scale);
        const float pg = hexen_hdr::scrgb_to_perceptual_01(Lg, hdr.inv_white_scale);
        const float pb = hexen_hdr::scrgb_to_perceptual_01(Lb, hdr.inv_white_scale);
        float or_, og, ob;
        hexen_hdr::apply_edit_scrgb_scalar(Lr, Lg, Lb, pr, pg, pb, 0.0f, 0.0f, 0.0f,
                                           hdr.sdr_white_scale, hdr.inv_white_scale, or_, og, ob);
        check(or_ == Lr && og == Lg && ob == Lb, "scalar 0-ULP identity failed");
    }

    // 2. NEON FP16 0-ULP identity across all 8 lanes simultaneously
    alignas(16) __fp16 lr[8], lg[8], lb[8], rr[8], rg[8], rb[8];
    for (int i = 0; i < 8; ++i) {
        lr[i] = (__fp16)samples[i][0];
        lg[i] = (__fp16)samples[i][1];
        lb[i] = (__fp16)samples[i][2];
    }
    const float16x8_t v_ws  = vdupq_n_f16((__fp16)hdr.sdr_white_scale);
    const float16x8_t v_iws = vdupq_n_f16((__fp16)hdr.inv_white_scale);
    const float16x8_t v_z   = vdupq_n_f16((__fp16)0.0f);
    const float16x8_t vlr = vld1q_f16(lr), vlg = vld1q_f16(lg), vlb = vld1q_f16(lb);
    const float16x8_t pr = hexen_hdr::scrgb_to_perceptual_01_f16(vlr, v_iws);
    const float16x8_t pg = hexen_hdr::scrgb_to_perceptual_01_f16(vlg, v_iws);
    const float16x8_t pb = hexen_hdr::scrgb_to_perceptual_01_f16(vlb, v_iws);
    float16x8_t out_r, out_g, out_b;
    hexen_hdr::apply_edit_scrgb_f16(vlr, vlg, vlb, pr, pg, pb, v_z, v_z, v_z, v_ws, v_iws, out_r, out_g, out_b);
    vst1q_f16(rr, out_r); vst1q_f16(rg, out_g); vst1q_f16(rb, out_b);
    for (int i = 0; i < 8; ++i) {
        check(f16_bits(rr[i]) == f16_bits(lr[i]) &&
              f16_bits(rg[i]) == f16_bits(lg[i]) &&
              f16_bits(rb[i]) == f16_bits(lb[i]),
              "NEON FP16 0-ULP identity failed (including 10,000 nits & negative WCG)");
    }

    // 3. Soft-knee perceptual discrimination above paper white (240 < 600 < 1500 < 4000 nits)
    const float p240  = hexen_hdr::scrgb_to_perceptual_01(240.0f  / 80.0f, hdr.inv_white_scale);
    const float p600  = hexen_hdr::scrgb_to_perceptual_01(600.0f  / 80.0f, hdr.inv_white_scale);
    const float p1500 = hexen_hdr::scrgb_to_perceptual_01(1500.0f / 80.0f, hdr.inv_white_scale);
    const float p4000 = hexen_hdr::scrgb_to_perceptual_01(4000.0f / 80.0f, hdr.inv_white_scale);
    check(p240 < p600 && p600 < p1500 && p1500 < p4000 && p4000 < 1.0f,
          "soft-knee perceptual proxy failed monotonic highlight discrimination");
    check((p4000 - p240) > 0.04f, "soft-knee highlight headroom too narrow");
}

static void test_proxy_parity_and_compose_highlights() {
    const int W = 128, H = 72;
    const auto hdr = hexen_hdr::HdrSurfaceParams::from_nits(240.0f);
    universal_teacher::UniversalTeacherEngine eng(
        universal_teacher::UniversalTeacherEngine::CompositorCanvasTag{}, 32, 18);
    eng.configure(W, H);
    returnal_fast::ThreadPool pool(4);

    // 1. Exact [R, G, B] channel parity between BGRA8 downsample_proxy and RGBA16F downsample_proxy_rgba16f
    //    Use distinct R, G, B bands below 0.75 * paper white so linear->sRGB matches BGRA8 closely.
    std::vector<uint8_t> src_bgra(size_t(W) * size_t(H) * 4u, 255);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const size_t o = (size_t(y) * size_t(W) + size_t(x)) * 4u;
            // Pure primary blocks: top-left red, top-right green, bottom-left blue, bottom-right warm midtone
            uint8_t r = 30, g = 30, b = 30;
            if (y < H / 2 && x < W / 2)      { r = 185; g = 25;  b = 15;  }
            else if (y < H / 2 && x >= W / 2){ r = 20;  g = 175; b = 35;  }
            else if (y >= H / 2 && x < W / 2){ r = 15;  g = 40;  b = 190; }
            else                             { r = 160; g = 115; b = 65;  }
            src_bgra[o + 0] = b;
            src_bgra[o + 1] = g;
            src_bgra[o + 2] = r;
            src_bgra[o + 3] = 255;
        }
    }
    std::vector<uint8_t> src_f16(size_t(W) * size_t(H) * 8u, 0);
    hexen_hdr::convert_bgra8_srgb_to_rgba16f_scrgb_neon(
        src_bgra.data(), W * 4, src_f16.data(), W * 8, W, H, hdr.sdr_white_scale);

    std::vector<float> p_bgra, p_f16;
    eng.downsample_proxy(src_bgra.data(), W * 4, p_bgra, pool);
    eng.downsample_proxy_rgba16f(src_f16.data(), W * 8, p_f16, hdr.inv_white_scale, pool);
    check(p_bgra.size() == p_f16.size() && !p_bgra.empty(), "proxy size mismatch");
    float max_ch_diff = 0.0f;
    for (size_t i = 0; i < p_bgra.size(); ++i) {
        max_ch_diff = std::max(max_ch_diff, std::fabs(p_bgra[i] - p_f16[i]));
    }
    check(max_ch_diff < 0.015f, "BGRA8 vs RGBA16F proxy channel parity exceeded 0.015");

    // 2. Uncapped 1,000-nit (12.5) and 4,000-nit (50.0) highlights + negative WCG in Fast & Native RGB-JBU
    __fp16* sf = reinterpret_cast<__fp16*>(src_f16.data());
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const size_t o = (size_t(y) * size_t(W) + size_t(x)) * 4u;
            if (x < 32) {
                sf[o + 0] = (__fp16)12.5f; sf[o + 1] = (__fp16)12.5f; sf[o + 2] = (__fp16)12.5f; // 1,000 nits
            } else if (x < 64) {
                sf[o + 0] = (__fp16)50.0f; sf[o + 1] = (__fp16)42.0f; sf[o + 2] = (__fp16)30.0f; // 4,000 nits
            } else if (x < 96) {
                sf[o + 0] = (__fp16)(-0.20f); sf[o + 1] = (__fp16)2.20f; sf[o + 2] = (__fp16)(-0.10f); // WCG green
            } else {
                sf[o + 0] = (__fp16)0.90f; sf[o + 1] = (__fp16)0.70f; sf[o + 2] = (__fp16)0.50f; // diffuse midtone
            }
            sf[o + 3] = (__fp16)1.0f;
        }
    }
    eng.downsample_proxy_rgba16f(src_f16.data(), W * 8, p_f16, hdr.inv_white_scale, pool);
    std::vector<float> zero_edit(p_f16.size(), 0.0f);
    std::vector<float> pos_edit(p_f16.size(), 0.12f);
    std::vector<uint8_t> dst_f16(size_t(W) * size_t(H) * 8u, 0);

    for (bool use_jbu : {false, true}) {
        // Zero edit -> 0-ULP bit-exact identity
        eng.compose_arrays_rgba16f(zero_edit.data(), p_f16.data(), src_f16.data(), W * 8,
                                   dst_f16.data(), W * 8, 255.0f, 1.75f, use_jbu, 0, 0, hdr, pool);
        check(std::memcmp(src_f16.data(), dst_f16.data(), src_f16.size()) == 0,
              use_jbu ? "JBU zero-edit not 0-ULP bit-exact" : "Fast zero-edit not 0-ULP bit-exact");

        // Positive edit -> highlights remain uncapped (>= 12.0 & >= 48.0), diffuse lifts cleanly, WCG stays finite!
        eng.compose_arrays_rgba16f(pos_edit.data(), p_f16.data(), src_f16.data(), W * 8,
                                   dst_f16.data(), W * 8, 255.0f, 1.50f, use_jbu, 0, 0, hdr, pool);
        const __fp16* df = reinterpret_cast<const __fp16*>(dst_f16.data());
        const size_t o1000 = (size_t(H / 2) * size_t(W) + 16u) * 4u;
        const size_t o4000 = (size_t(H / 2) * size_t(W) + 48u) * 4u;
        const size_t owcg  = (size_t(H / 2) * size_t(W) + 80u) * 4u;
        const size_t omid  = (size_t(H / 2) * size_t(W) + 112u) * 4u;
        check(float(df[o1000 + 0]) >= 12.4f, "1,000-nit highlight clipped or dimmed");
        check(float(df[o4000 + 0]) >= 49.5f, "4,000-nit highlight clipped or dimmed");
        check(float(df[owcg + 0]) >= -0.25f && float(df[owcg + 1]) > 2.20f, "WCG primary corrupted");
        check(float(df[omid + 0]) > 1.10f && float(df[omid + 3]) == 1.0f, "diffuse relighting or alpha wrong");
    }
}

static void test_lens_tonemap() {
    // The viewport can move after publication. Check the whole surface,
    // including odd rows, scalar tails and the untouched pitch padding.
    for (int w : {93, 641, 1024}) {
        constexpr int h=313;
        const int sp=w*8+16, dp=w*4+12;
        std::vector<__fp16> src(size_t(sp/2)*h);
        for(size_t i=0;i<src.size();++i) src[i]=__fp16((int(i*719%1441)-25)/100.f);
        auto pixels=reinterpret_cast<const uint8_t*>(src.data());
        std::vector<uint8_t> reference(size_t(dp)*h,0xa5);
        hexen_hdr::tonemap_rgba16f_to_bgra8_srgb_neon(pixels,sp,reference.data(),dp,w,h,0.4f);
        for(int count : {1,4,8}) {
            returnal_fast::ThreadPool pool(count);
            pool.set_balance_compose(true);
            for(bool shared : {false,true}) {
                pool.set_share_cpu(shared);
                std::vector<uint8_t> out(reference.size(),0xa5);
                hexen_hdr::tonemap_lens(pool,pixels,sp,out.data(),dp,w,h,0.4f);
                check(out==reference,"lens HDR conversion changed pixels or padding");
            }
        }
    }
}

static void test_post_view_and_converters() {
    const int W = 96, H = 48;
    const auto hdr = hexen_hdr::HdrSurfaceParams::from_nits(240.0f);

    // 1. PQ R10G10B10A2 -> RGBA16F scRGB conversion (code 512 ~ 100 nits -> ~1.25 scRGB, code 1023 -> 125 scRGB)
    std::vector<uint32_t> pq_src(size_t(W) * size_t(H), 0);
    for (int i = 0; i < W * H; ++i) {
        const uint32_t code = (i % 2 == 0) ? 520u : 768u;
        pq_src[size_t(i)] = (code) | (code << 10) | (code << 20) | (3u << 30);
    }
    std::vector<uint8_t> scrgb(size_t(W) * size_t(H) * 8u, 0);
    hexen_hdr::convert_r10g10b10a2_pq_to_rgba16f_scrgb_neon(
        reinterpret_cast<const uint8_t*>(pq_src.data()), W * 4, scrgb.data(), W * 8, W, H);
    const __fp16* sf = reinterpret_cast<const __fp16*>(scrgb.data());
    // Gray PQ520 (~100 nits => ~1.25 scRGB) and PQ768 (~1000 nits => ~12.5 scRGB)
    check(float(sf[0]) > 1.0f && float(sf[0]) < 1.8f, "PQ520 -> scRGB luminance out of range");
    check(float(sf[4]) > 10.0f && float(sf[4]) < 16.0f, "PQ768 -> scRGB 1000-nit luminance out of range");

    // 2. Tonemap RGBA16F -> BGRA8 preserves relative ordering without overflowing
    std::vector<uint8_t> tm(size_t(W) * size_t(H) * 4u, 0);
    hexen_hdr::tonemap_rgba16f_to_bgra8_srgb_neon(scrgb.data(), W * 8, tm.data(), W * 4, W, H, hdr.inv_white_scale);
    check(tm[2] > 120 && tm[6] > tm[2] && tm[3] == 255, "RGBA16F -> BGRA8 tonemap ordering failed");

    // 3. Strided perceptual signature scan (static vs changed)
    std::vector<uint8_t> sig0(size_t((W + 7) / 8) * size_t((H + 7) / 8) * 3u, 0);
    std::vector<uint8_t> sig1(sig0.size(), 0);
    size_t changed = 999; int max_diff = 999;
    hexen_hdr::scan_strided_rgba16f_signature_u8_neon(scrgb.data(), W * 8, W, H, 8, 8, hdr.inv_white_scale,
                                                      sig0.data(), nullptr, false, changed, max_diff);
    hexen_hdr::scan_strided_rgba16f_signature_u8_neon(scrgb.data(), W * 8, W, H, 8, 8, hdr.inv_white_scale,
                                                      sig1.data(), sig0.data(), true, changed, max_diff);
    check(changed == 0 && max_diff == 0, "identical RGBA16F frame reported changes");
    reinterpret_cast<__fp16*>(scrgb.data())[0] = (__fp16)50.0f;
    hexen_hdr::scan_strided_rgba16f_signature_u8_neon(scrgb.data(), W * 8, W, H, 8, 8, hdr.inv_white_scale,
                                                      sig1.data(), sig0.data(), true, changed, max_diff);
    check(changed >= 1 && max_diff > 10, "changed RGBA16F frame not detected");

    // 4. OverlayPostView::apply_row_rgba16f (Split Wipe, Loupe, X-Ray 1/2, HUD Guard)
    std::vector<uint8_t> src_row(size_t(W) * 8u, 0), dst_row(size_t(W) * 8u, 0);
    __fp16* sr = reinterpret_cast<__fp16*>(src_row.data());
    __fp16* dr = reinterpret_cast<__fp16*>(dst_row.data());
    for (int x = 0; x < W; ++x) {
        sr[x * 4 + 0] = (__fp16)(0.80f * hdr.sdr_white_scale);
        sr[x * 4 + 1] = (__fp16)(0.80f * hdr.sdr_white_scale);
        sr[x * 4 + 2] = (__fp16)(0.80f * hdr.sdr_white_scale);
        sr[x * 4 + 3] = (__fp16)1.0f;
        dr[x * 4 + 0] = (__fp16)(0.40f * hdr.sdr_white_scale);
        dr[x * 4 + 1] = (__fp16)(0.40f * hdr.sdr_white_scale);
        dr[x * 4 + 2] = (__fp16)(0.40f * hdr.sdr_white_scale);
        dr[x * 4 + 3] = (__fp16)1.0f;
    }
    overlay_extras::OverlayPostView pv{};
    pv.hud_guard = true;
    auto d_hud = dst_row;
    pv.apply_row_rgba16f(10, W, src_row.data(), d_hud.data(), 0, hdr.sdr_white_scale);
    check(float(reinterpret_cast<__fp16*>(d_hud.data())[0]) > 0.55f * hdr.sdr_white_scale,
          "RGBA16F HUD Guard did not protect bright white HUD text");

    pv.hud_guard = false;
    pv.split_mode = 1;
    auto d_spl = dst_row;
    pv.apply_row_rgba16f(10, W, src_row.data(), d_spl.data(), W / 2, hdr.sdr_white_scale);
    check(float(reinterpret_cast<__fp16*>(d_spl.data())[0]) == float(sr[0]), "RGBA16F split left not raw");
    check(float(reinterpret_cast<__fp16*>(d_spl.data())[(W - 1) * 4]) == float(dr[(W - 1) * 4]), "RGBA16F split right changed");

    pv.split_mode = 5; pv.cursor_x = W / 2; pv.cursor_y = 10; pv.loupe_half = 16;
    auto d_lp = dst_row;
    pv.apply_row_rgba16f(10, W, src_row.data(), d_lp.data(), 0, hdr.sdr_white_scale);
    check(float(reinterpret_cast<__fp16*>(d_lp.data())[0]) == float(sr[0]), "RGBA16F loupe outside not raw");
    check(float(reinterpret_cast<__fp16*>(d_lp.data())[(W / 2) * 4]) == float(dr[(W / 2) * 4]), "RGBA16F loupe center not enhanced");

    pv.split_mode = 0; pv.xray_mode = 1;
    auto d_x1 = dst_row;
    pv.apply_row_rgba16f(10, W, src_row.data(), d_x1.data(), 0, hdr.sdr_white_scale);
    check(float(reinterpret_cast<__fp16*>(d_x1.data())[0]) < 0.214f * hdr.sdr_white_scale, "RGBA16F X-Ray delta direction wrong");

    pv.xray_mode = 2;
    auto d_x2 = dst_row;
    pv.apply_row_rgba16f(10, W, src_row.data(), d_x2.data(), 0, hdr.sdr_white_scale);
    check(float(reinterpret_cast<__fp16*>(d_x2.data())[2]) > float(reinterpret_cast<__fp16*>(d_x2.data())[0]),
          "RGBA16F X-Ray heatmap AO should be cyan (B > R)");
}

static void test_live_d3d11_dcomp_hdr_swapchain() {
    // 1. Live Windows DisplayConfig + DXGI 1.6 monitor query
    const auto minfo = hexen_hdr::query_monitor_hdr_info(nullptr);
    check(minfo.queried_ok, "query_monitor_hdr_info(nullptr) failed");
    check(minfo.sdr_white_nits >= 80.0f && minfo.sdr_white_nits <= 480.0f, "sdr_white_nits out of bounds");
    std::printf("[hdr_test] Monitor HDR: supported=%d enabled=%d acm=%d sdr_white=%.0f nits max=%.0f nits bpc=%d\n",
                int(minfo.hdr_supported), int(minfo.hdr_enabled), int(minfo.acm_active),
                minfo.sdr_white_nits, minfo.max_luminance_nits, minfo.bits_per_color);

    // 2. Live Adreno D3D11 + DirectComposition R16G16B16A16_FLOAT + G10_NONE_P709 swapchain
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    check(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                      D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                      D3D11_SDK_VERSION, dev.GetAddressOf(), nullptr, ctx.GetAddressOf())),
          "D3D11CreateDevice failed");
    ComPtr<IDXGIDevice1> dxgi_dev;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    check(SUCCEEDED(dev.As(&dxgi_dev)), "IDXGIDevice1");
    check(SUCCEEDED(dxgi_dev->GetAdapter(adapter.GetAddressOf())), "GetAdapter");
    check(SUCCEEDED(adapter->GetParent(IID_PPV_ARGS(factory.GetAddressOf()))), "GetParent");

    ComPtr<IDCompositionDevice> dcomp_dev;
    check(SUCCEEDED(DCompositionCreateDevice(dxgi_dev.Get(), IID_PPV_ARGS(dcomp_dev.GetAddressOf()))),
          "DCompositionCreateDevice");

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HexEnHdrUnitTestWin";
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                wc.lpszClassName, L"HexEnHdrTest", WS_POPUP,
                                0, 0, 256, 144, nullptr, nullptr, wc.hInstance, nullptr);
    check(hwnd != nullptr, "CreateWindowExW failed");

    DXGI_SWAP_CHAIN_DESC1 scd{};
    scd.Width = 256;
    scd.Height = 146; // h + 2 MPO-safe height
    scd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 3;
    scd.Scaling = DXGI_SCALING_STRETCH;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    ComPtr<IDXGISwapChain1> sc;
    check(SUCCEEDED(factory->CreateSwapChainForComposition(dev.Get(), &scd, nullptr, sc.GetAddressOf())),
          "CreateSwapChainForComposition(R16G16B16A16_FLOAT) failed");

    ComPtr<IDXGISwapChain3> sc3;
    UINT cs_sup = 0;
    check(SUCCEEDED(sc.As(&sc3)), "QI IDXGISwapChain3");
    check(SUCCEEDED(sc3->CheckColorSpaceSupport(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709, &cs_sup)) &&
          (cs_sup & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) != 0,
          "CheckColorSpaceSupport(G10_NONE_P709) unsupported");
    check(SUCCEEDED(sc3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709)),
          "SetColorSpace1(G10_NONE_P709) failed");

    ComPtr<IDCompositionTarget> target;
    ComPtr<IDCompositionVisual> visual;
    check(SUCCEEDED(dcomp_dev->CreateTargetForHwnd(hwnd, TRUE, target.GetAddressOf())), "CreateTargetForHwnd");
    check(SUCCEEDED(dcomp_dev->CreateVisual(visual.GetAddressOf())), "CreateVisual");
    check(SUCCEEDED(visual->SetContent(sc.Get())), "SetContent");
    check(SUCCEEDED(target->SetRoot(visual.Get())), "SetRoot");
    check(SUCCEEDED(dcomp_dev->Commit()), "Commit");

    std::vector<__fp16> img(size_t(256) * size_t(146) * 4u, (__fp16)0.0f);
    for (size_t i = 0; i < 256u * 144u; ++i) {
        img[i * 4 + 0] = (__fp16)12.5f; // 1,000 nit HDR red
        img[i * 4 + 1] = (__fp16)3.0f;
        img[i * 4 + 2] = (__fp16)1.0f;
        img[i * 4 + 3] = (__fp16)1.0f;
    }
    ComPtr<ID3D11Texture2D> back;
    check(SUCCEEDED(sc->GetBuffer(0, IID_PPV_ARGS(back.GetAddressOf()))), "GetBuffer(0)");
    ctx->UpdateSubresource(back.Get(), 0, nullptr, img.data(), 256u * 8u, 0);
    DXGI_PRESENT_PARAMETERS pp{};
    const HRESULT phr = sc->Present1(0, 0, &pp);
    check(phr == S_OK || phr == DXGI_STATUS_OCCLUDED, "Present1(R16G16B16A16_FLOAT) failed");

    target->SetRoot(nullptr);
    dcomp_dev->Commit();
    DestroyWindow(hwnd);
    std::printf("[hdr_test] Live D3D11+DComp R16G16B16A16_FLOAT + G10_NONE_P709 Present1: PASS (hr=0x%08lx)\n",
                static_cast<unsigned long>(phr));
}

int main() {
    test_identity_and_wcg();
    test_proxy_parity_and_compose_highlights();
    test_lens_tonemap();
    test_post_view_and_converters();
    test_live_d3d11_dcomp_hdr_swapchain();
    std::printf("[hdr_test] ALL HDR PIPELINE TESTS PASSED\n");
    return 0;
}
"""


def run_hdr_probe() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / "hdr_pipeline_test.cpp"
        exe = Path(tmp) / "hdr_pipeline_test.exe"
        src.write_text(CPP_SOURCE, encoding="utf-8")
        subprocess.run(
            [
                str(overlay.COMPILER), "-std=c++17", "-O3", "-ffp-contract=off",
                "-static", "-Wl,--stack,8388608", "-march=armv8.6-a+fp16+dotprod+i8mm",
                "-D_WIN32_WINNT=0x0A00",
                f"-I{ROOT / 'native'}",
                str(src), "-o", str(exe),
                "-ld3d11", "-ldxgi", "-ldcomp", "-luser32", "-lgdi32",
            ],
            cwd=ROOT, check=True, timeout=120,
        )
        subprocess.run([str(exe)], cwd=ROOT, check=True, timeout=60)


@unittest.skipUnless(
    sys.platform == "win32" and is_arm_windows() and overlay.COMPILER.is_file(),
    "requires Windows ARM64 and the native overlay compiler",
)
class HdrPipelineTests(unittest.TestCase):
    def test_hdr_math_compose_and_live_dcomp_swapchain(self):
        run_hdr_probe()


if __name__ == "__main__":
    run_hdr_probe()
