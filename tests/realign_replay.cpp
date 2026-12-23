// Offscreen ARM64 D3D11 + HLSL realignment replay harness for Step 1/Step 2 studies.
// Exercises verbatim shipping Alignment + RegionGuard + LocalMotion + hybrid_shader.hpp
// (`shipping` +-4 vs `wide8` +-8 vs `wide12` +-12 refineMotion) without WGC, DComp, or QNN.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "hdr_pipeline.hpp"
#include "hybrid_shader.hpp"
#include "json.hpp"
#include "regional_motion.hpp"
#include "universal_teacher_engine.hpp"

using Json = nlohmann::json;
using Microsoft::WRL::ComPtr;
using Engine = universal_teacher::UniversalTeacherEngine;
namespace fs = std::filesystem;

namespace {

void hr_check(HRESULT hr, const char* op) {
    if (FAILED(hr)) {
        std::ostringstream os;
        os << op << " failed HRESULT 0x" << std::hex << unsigned(hr);
        throw std::runtime_error(os.str());
    }
}

void replace_once(std::string& s, const std::string& from, const std::string& to) {
    const size_t pos = s.find(from);
    if (pos == std::string::npos)
        throw std::runtime_error("Shader patch anchor not found: " + from);
    if (s.find(from, pos + from.size()) != std::string::npos)
        throw std::runtime_error("Shader patch anchor not unique: " + from);
    s.replace(pos, from.size(), to);
}

std::string build_patched_hlsl(int half_range) {
    std::string src(hexen::gpu::shaders);
    src.erase(std::remove(src.begin(), src.end(), '\r'), src.end());
    if (half_range == 4)
        return src;
    const int side = 2 * half_range + 1;
    const int count = side * side;
    const int center_idx = (count - 1) / 2;
    replace_once(src, "for(int i=-1;i<81;i++)", "for(int i=-1;i<" + std::to_string(count) + ";i++)");
    replace_once(src, "i%9-4,i/9-4",
                 "i%" + std::to_string(side) + "-" + std::to_string(half_range) + ",i/" +
                     std::to_string(side) + "-" + std::to_string(half_range));
    replace_once(src, "if(i==40) continue;", "if(i==" + std::to_string(center_idx) + ") continue;");
    return src;
}

template <typename T>
std::vector<T> read_bin(const std::string& path, size_t expected_count = 0) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f)
        throw std::runtime_error("Failed to open binary file: " + path);
    const std::streamsize sz = f.tellg();
    if (sz < 0 || (size_t(sz) % sizeof(T)) != 0)
        throw std::runtime_error("Invalid binary file size: " + path);
    const size_t n = size_t(sz) / sizeof(T);
    if (expected_count && n != expected_count)
        throw std::runtime_error("Unexpected element count in " + path + ": got " + std::to_string(n) +
                                 " expected " + std::to_string(expected_count));
    std::vector<T> out(n);
    f.seekg(0);
    if (sz > 0 && !f.read(reinterpret_cast<char*>(out.data()), sz))
        throw std::runtime_error("Failed to read binary file: " + path);
    return out;
}

void write_f32_bin(const fs::path& path, const std::vector<float>& data) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f)
        throw std::runtime_error("Failed to write crop file: " + path.string());
    if (!data.empty())
        f.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size() * sizeof(float)));
}

float fast_p99(std::vector<float>& scratch) {
    if (scratch.empty())
        return 0.0f;
    const size_t n = scratch.size();
    const size_t k = std::min(n - 1, size_t(std::floor(0.99 * double(n - 1))));
    std::nth_element(scratch.begin(), scratch.begin() + std::ptrdiff_t(k), scratch.end());
    return scratch[k];
}

struct Settings {
    int width, height, out_width, out_height, action, hdr;
    float white;
    int rounded;
};
struct Alignment {
    float dx, dy, gain, age;
    int cx, cy, lock, regional;
};
struct GridView {
    int grid1_w, grid1_h, grid2_w, grid2_h, split_x, split_mode, pad0, pad1;
};
static_assert(sizeof(Settings) == 32 && sizeof(Alignment) == 32 && sizeof(GridView) == 32);

struct D3DContext {
    static constexpr int GW1 = 320, GH1 = 192, GW2 = 384, GH2 = 224;
    static constexpr int COMPACT_W = 384, COMPACT_H = 416;
    static constexpr int FLOW_W = 24, FLOW_H = 14;
    static constexpr DXGI_FORMAT FMT = DXGI_FORMAT_R16G16B16A16_FLOAT;

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11VertexShader> vs;
    std::array<ComPtr<ID3D11PixelShader>, 3> ps_arm; // 0=ship(+-4), 1=wide8(+-8), 2=wide12(+-12)
    ComPtr<ID3D11Buffer> cb_settings, cb_align, cb_grid;

    ComPtr<ID3D11Texture2D> compact_tex, compact_stage;
    ComPtr<ID3D11RenderTargetView> compact_rtv;
    ComPtr<ID3D11ShaderResourceView> compact_srv;

    ComPtr<ID3D11Texture2D> flow_tex, flow_stage;
    ComPtr<ID3D11RenderTargetView> flow_rtv;
    ComPtr<ID3D11ShaderResourceView> flow_srv;

    ComPtr<ID3D11Texture2D> edit_tex, guide_tex;
    ComPtr<ID3D11ShaderResourceView> edit_srv, guide_srv;

    int cur_w = 0, cur_h = 0;
    ComPtr<ID3D11Texture2D> base_tex, out_tex, out_stage;
    ComPtr<ID3D11ShaderResourceView> base_srv;
    ComPtr<ID3D11RenderTargetView> out_rtv;

    returnal_fast::ThreadPool pool{4};
    Engine engine{Engine::CompositorCanvasTag{}, GW2, GH2};
    universal_teacher::LocalMotion local_field;
    hexen::RegionGuard guard;
    float smooth_weight = 1.0f;

    std::string active_seq_group;
    std::unordered_map<std::string, std::vector<float>> seq_prev_err;

    ComPtr<ID3D11Texture2D> make_tex(int w, int h, UINT bind, DXGI_FORMAT fmt = FMT) const {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = UINT(w);
        d.Height = UINT(h);
        d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
        d.Format = fmt;
        d.BindFlags = bind;
        if (!bind) {
            d.Usage = D3D11_USAGE_STAGING;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        }
        ComPtr<ID3D11Texture2D> t;
        hr_check(dev->CreateTexture2D(&d, nullptr, &t), "CreateTexture2D");
        return t;
    }

    ComPtr<ID3D11Buffer> make_cb() const {
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = 32;
        b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        ComPtr<ID3D11Buffer> cb;
        hr_check(dev->CreateBuffer(&b, nullptr, &cb), "CreateBuffer");
        return cb;
    }

    D3DContext() {
        hr_check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx),
                 "D3D11CreateDevice");

        auto compile_hlsl = [](const std::string& hlsl, const char* entry, const char* profile) {
            D3D_SHADER_MACRO defs[] = {{"HEXEN_LIVE", "1"}, {nullptr, nullptr}};
            ComPtr<ID3DBlob> code, err;
            HRESULT hr = D3DCompile(hlsl.data(), hlsl.size(), nullptr, defs, nullptr, entry, profile,
                                    D3DCOMPILE_IEEE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
            if (FAILED(hr) && err)
                throw std::runtime_error(std::string("D3DCompile: ") + static_cast<const char*>(err->GetBufferPointer()));
            hr_check(hr, "D3DCompile");
            return code;
        };

        const std::string base_src = build_patched_hlsl(4);
        auto vs_blob = compile_hlsl(base_src, "vs", "vs_5_0");
        hr_check(dev->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &vs), "VS");

        const int ranges[3] = {4, 8, 12};
        for (int k = 0; k < 3; ++k) {
            const std::string s = build_patched_hlsl(ranges[k]);
            auto ps_blob = compile_hlsl(s, "ps", "ps_5_0");
            hr_check(dev->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &ps_arm[k]),
                     "PS");
        }

        cb_settings = make_cb();
        cb_align = make_cb();
        cb_grid = make_cb();

        compact_tex = make_tex(COMPACT_W, COMPACT_H, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        compact_stage = make_tex(COMPACT_W, COMPACT_H, 0);
        hr_check(dev->CreateRenderTargetView(compact_tex.Get(), nullptr, &compact_rtv), "compact RTV");
        hr_check(dev->CreateShaderResourceView(compact_tex.Get(), nullptr, &compact_srv), "compact SRV");

        flow_tex = make_tex(FLOW_W, FLOW_H, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        flow_stage = make_tex(FLOW_W, FLOW_H, 0);
        hr_check(dev->CreateRenderTargetView(flow_tex.Get(), nullptr, &flow_rtv), "flow RTV");
        hr_check(dev->CreateShaderResourceView(flow_tex.Get(), nullptr, &flow_srv), "flow SRV");

        edit_tex = make_tex(GW2, GH2, D3D11_BIND_SHADER_RESOURCE);
        guide_tex = make_tex(GW2, GH2, D3D11_BIND_SHADER_RESOURCE);
        hr_check(dev->CreateShaderResourceView(edit_tex.Get(), nullptr, &edit_srv), "edit SRV");
        hr_check(dev->CreateShaderResourceView(guide_tex.Get(), nullptr, &guide_srv), "guide SRV");
    }

    void ensure_resolution(int w, int h) {
        if (w == cur_w && h == cur_h)
            return;
        cur_w = w;
        cur_h = h;
        base_tex = make_tex(w, h, D3D11_BIND_SHADER_RESOURCE);
        hr_check(dev->CreateShaderResourceView(base_tex.Get(), nullptr, &base_srv), "base SRV");
        out_tex = make_tex(w, h, D3D11_BIND_RENDER_TARGET);
        out_stage = make_tex(w, h, 0);
        hr_check(dev->CreateRenderTargetView(out_tex.Get(), nullptr, &out_rtv), "out RTV");
        engine.configure(w, h);
    }

    void upload_base(const __fp16* rgba16f, int w, int h) {
        ensure_resolution(w, h);
        ctx->UpdateSubresource(base_tex.Get(), 0, nullptr, rgba16f, UINT(w * 8), 0);
    }

    void upload_grids(const __fp16* packed_edit4, const __fp16* packed_guide4) {
        ctx->UpdateSubresource(edit_tex.Get(), 0, nullptr, packed_edit4, UINT(GW2 * 8), 0);
        ctx->UpdateSubresource(guide_tex.Get(), 0, nullptr, packed_guide4, UINT(GW2 * 8), 0);
    }

    void draw_pass(int arm_idx, ID3D11RenderTargetView* target, int action, const Alignment& a, float white = 2.0f,
                   int rounded = 1) {
        const int ow = (action == 1) ? COMPACT_W : (action == 2 ? FLOW_W : cur_w);
        const int oh = (action == 1) ? COMPACT_H : (action == 2 ? FLOW_H : cur_h);
        Settings s{cur_w, cur_h, ow, oh, action, 1, white, rounded};
        GridView gv{GW1, GH1, GW2, GH2, 0, 0, 0, 0};
        ctx->UpdateSubresource(cb_settings.Get(), 0, nullptr, &s, 0, 0);
        ctx->UpdateSubresource(cb_align.Get(), 0, nullptr, &a, 0, 0);
        ctx->UpdateSubresource(cb_grid.Get(), 0, nullptr, &gv, 0, 0);
        ID3D11Buffer* cbs[3] = {cb_settings.Get(), cb_align.Get(), cb_grid.Get()};
        ctx->PSSetConstantBuffers(0, 3, cbs);
        ctx->OMSetRenderTargets(1, &target, nullptr);
        D3D11_VIEWPORT vp{0.f, 0.f, float(ow), float(oh), 0.f, 1.f};
        ctx->RSSetViewports(1, &vp);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs.Get(), nullptr, 0);
        ctx->PSSetShader(ps_arm[size_t(arm_idx)].Get(), nullptr, 0);
        ID3D11ShaderResourceView* srvs[5] = {
            base_srv.Get(),
            edit_srv.Get(),
            guide_srv.Get(),
            (action == 1) ? nullptr : compact_srv.Get(),
            (action == 7) ? flow_srv.Get() : nullptr,
        };
        ctx->PSSetShaderResources(0, 5, srvs);
        ctx->Draw(3, 0);
        ID3D11ShaderResourceView* null_srvs[5]{};
        ID3D11RenderTargetView* null_rtvs[1]{};
        ctx->PSSetShaderResources(0, 5, null_srvs);
        ctx->OMSetRenderTargets(1, null_rtvs, nullptr);
    }

    std::vector<__fp16> read_out() {
        ctx->CopyResource(out_stage.Get(), out_tex.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        hr_check(ctx->Map(out_stage.Get(), 0, D3D11_MAP_READ, 0, &m), "Map out_stage");
        std::vector<__fp16> out(size_t(cur_w) * size_t(cur_h) * 4);
        const size_t row_bytes = size_t(cur_w) * 8;
        for (int y = 0; y < cur_h; ++y) {
            std::memcpy(out.data() + size_t(y) * size_t(cur_w) * 4,
                        static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch, row_bytes);
        }
        ctx->Unmap(out_stage.Get(), 0);
        return out;
    }

    std::vector<float> read_compact_g2() {
        ctx->CopyResource(compact_stage.Get(), compact_tex.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        hr_check(ctx->Map(compact_stage.Get(), 0, D3D11_MAP_READ, 0, &m), "Map compact_stage");
        std::vector<float> out(size_t(GW2) * size_t(GH2) * 3);
        for (int y = 0; y < GH2; ++y) {
            const auto* src = reinterpret_cast<const __fp16*>(
                static_cast<const uint8_t*>(m.pData) + size_t(GH1 + y) * m.RowPitch);
            float* dst = out.data() + size_t(y) * size_t(GW2) * 3;
            for (int x = 0; x < GW2; ++x) {
                dst[3 * x + 0] = float(src[4 * x + 0]);
                dst[3 * x + 1] = float(src[4 * x + 1]);
                dst[3 * x + 2] = float(src[4 * x + 2]);
            }
        }
        ctx->Unmap(compact_stage.Get(), 0);
        return out;
    }

    int count_nonzero_flow() {
        ctx->CopyResource(flow_stage.Get(), flow_tex.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        hr_check(ctx->Map(flow_stage.Get(), 0, D3D11_MAP_READ, 0, &m), "Map flow_stage");
        int nz = 0;
        for (int y = 0; y < FLOW_H; ++y) {
            const auto* p = reinterpret_cast<const __fp16*>(static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch);
            for (int x = 0; x < FLOW_W; ++x) {
                if (std::fabs(float(p[4 * x + 0])) > 1e-3f || std::fabs(float(p[4 * x + 1])) > 1e-3f)
                    ++nz;
            }
        }
        ctx->Unmap(flow_stage.Get(), 0);
        return nz;
    }

    struct PrepAlignment {
        bool accept = false;
        bool recovered = false;
        bool identity_match = false;
        bool unit_alpha = true;
        int dx = 0, dy = 0;
        float sub_dx = 0.0f, sub_dy = 0.0f;
        float weight = 1.0f;
        float age_weight = 1.0f;
        const universal_teacher::LocalMotion* motion = nullptr;
        std::vector<__fp16> packed_edit, packed_guide;
    };

    PrepAlignment prepare_shipping_alignment(const std::vector<float>& edit_proxy,
                                             const std::vector<float>& edit_delta,
                                             const std::vector<float>& last_proxy,
                                             bool identity_age1,
                                             double age_ms,
                                             double period_ms,
                                             bool is_seq,
                                             double prev_stamp_ms,
                                             double now_stamp_ms) {
        PrepAlignment res;
        if (!is_seq) {
            smooth_weight = 1.0f;
            local_field.clear_path();
        }
        if (identity_age1) {
            res.accept = true;
            res.identity_match = true;
            res.weight = 1.0f;
            smooth_weight = 1.0f;
        } else {
            res.accept = engine.align_display(edit_proxy, last_proxy, res.dx, res.dy, true, pan::Mode::Guarded,
                                              &res.recovered, &res.weight, &res.sub_dx, &res.sub_dy);
            if (res.accept &&
                hexen::RegionGuard::refine(edit_proxy.data(), last_proxy.data(), GW2, GH2, res.dx, res.dy)) {
                res.sub_dx = res.sub_dy = 0.0f;
            } else if (!res.accept &&
                       hexen::RegionGuard::recover(edit_proxy.data(), last_proxy.data(), GW2, GH2, res.dx, res.dy)) {
                res.accept = true;
                res.sub_dx = res.sub_dy = 0.0f;
            }
            if (res.accept && (res.dx || res.dy))
                hexen::RegionGuard::phase(edit_proxy.data(), last_proxy.data(), GW2, GH2, res.dx, res.dy, res.sub_dx,
                                          res.sub_dy);
            if (!res.accept) {
                smooth_weight = 0.0f;
                local_field.clear_path();
            } else {
                const float tw = res.recovered ? res.weight : 1.0f;
                if (tw < smooth_weight)
                    smooth_weight = 0.35f * smooth_weight + 0.65f * tw;
                else if (tw > smooth_weight)
                    smooth_weight = std::min(tw, smooth_weight + 0.34f);
                res.weight = smooth_weight;
            }
        }

        if (is_seq) {
            if (res.accept)
                local_field.observe(last_proxy, GW2, GH2, prev_stamp_ms > 0 ? prev_stamp_ms : now_stamp_ms, pool);
            else
                local_field.clear_path();
        }

        res.age_weight = hexen::hybrid_age_weight(age_ms, period_ms, period_ms, 16.5, identity_age1, true);
        if (res.age_weight <= 0.0f)
            res.accept = false;

        if (!res.accept)
            return res;

        if (!identity_age1) {
            if (local_field.build(edit_proxy, edit_delta, last_proxy, GW2, GH2, res.dx, res.dy, pool))
                res.motion = &local_field;
        }

        auto row = [&](int y, bool colors) -> const float* {
            const float* p = colors ? edit_proxy.data() : edit_delta.data();
            return res.motion ? res.motion->row(p, y, GW2 * 3, colors) : p + size_t(y) * size_t(GW2) * 3;
        };

        if (!res.identity_match) {
            if (!guard.build([&](int y) { return row(y, true); }, last_proxy.data(), GW2, GH2, res.dx, res.dy)) {
                res.accept = false;
                return res;
            }
        }

        res.unit_alpha = res.identity_match;
        res.packed_edit.resize(size_t(GW2) * GH2 * 4);
        res.packed_guide.resize(size_t(GW2) * GH2 * 4);
        for (int y = 0; y < GH2; ++y) {
            const float* g = row(y, true);
            const float* e = row(y, false);
            for (int x = 0; x < GW2; x += 4) {
                const int pos = y * GW2 + x;
                const auto ed = vld3q_f32(e + 3 * x);
                const auto gd = vld3q_f32(g + 3 * x);
                float16x4x4_t a{}, b{};
                for (int k = 0; k < 3; ++k) {
                    a.val[k] = vcvt_f16_f32(ed.val[k]);
                    b.val[k] = vcvt_f16_f32(gd.val[k]);
                }
                b.val[3] = res.unit_alpha ? vdup_n_f16(1.f) : guard.alpha(size_t(pos));
                vst4_f16(res.packed_edit.data() + 4 * pos, a);
                vst4_f16(res.packed_guide.data() + 4 * pos, b);
            }
        }
        return res;
    }

    static std::vector<__fp16> pack_unmasked_grids(const std::vector<float>& proxy3,
                                                   const std::vector<float>& edit3,
                                                   std::vector<__fp16>& packed_edit_out) {
        std::vector<__fp16> packed_guide(size_t(GW2) * GH2 * 4);
        packed_edit_out.resize(size_t(GW2) * GH2 * 4);
        for (int i = 0; i < GW2 * GH2; ++i) {
            packed_edit_out[4 * i + 0] = __fp16(edit3[3 * i + 0]);
            packed_edit_out[4 * i + 1] = __fp16(edit3[3 * i + 1]);
            packed_edit_out[4 * i + 2] = __fp16(edit3[3 * i + 2]);
            packed_edit_out[4 * i + 3] = __fp16(0.f);
            packed_guide[4 * i + 0] = __fp16(proxy3[3 * i + 0]);
            packed_guide[4 * i + 1] = __fp16(proxy3[3 * i + 1]);
            packed_guide[4 * i + 2] = __fp16(proxy3[3 * i + 2]);
            packed_guide[4 * i + 3] = __fp16(1.f);
        }
        return packed_guide;
    }
};

struct RegionAccum {
    double sum_abs = 0.0;
    double sum_abs_nocorr = 0.0;
    double max_abs = 0.0;
    double worst_glow = -1e9;
    size_t count = 0;
    std::vector<float> sample_c, sample_n;
};

Json compute_metrics_vs_fresh(const std::vector<__fp16>& cand,
                              const std::vector<__fp16>& fresh,
                              const std::vector<__fp16>& base,
                              const std::vector<uint8_t>& masks,
                              int w,
                              int h,
                              float white) {
    const float inv_w = 1.0f / std::max(1e-4f, white);
    const bool has_mask = masks.size() == size_t(w) * size_t(h);
    std::array<RegionAccum, 6> acc; // 0=whole,1=edge40,2=hud12,3=small16,4=menu_reg,5=menu_stk
    const size_t total_px = size_t(w) * size_t(h);
    const size_t whole_stride = std::max<size_t>(1, (total_px * 3) / 180000);
    std::array<size_t, 6> strides{whole_stride, 16, 12, 8, 12, 8};

    auto push_px = [&](int idx, float c_abs, float n_abs, float signed_c) {
        auto& r = acc[idx];
        r.sum_abs += double(c_abs);
        r.sum_abs_nocorr += double(n_abs);
        if (c_abs > r.max_abs)
            r.max_abs = double(c_abs);
        if (signed_c > r.worst_glow)
            r.worst_glow = double(signed_c);
        if ((r.count % strides[idx]) == 0) {
            r.sample_c.push_back(c_abs);
            r.sample_n.push_back(n_abs);
        }
        ++r.count;
    };

    for (size_t i = 0; i < total_px; ++i) {
        const uint8_t m = has_mask ? masks[i] : 0;
        const size_t k = 4 * i;
        for (int ch = 0; ch < 3; ++ch) {
            const float fv = float(fresh[k + ch]);
            const float dv = (float(cand[k + ch]) - fv) * inv_w;
            const float ca = std::fabs(dv);
            const float na = std::fabs((float(base[k + ch]) - fv) * inv_w);
            if ((i & 1u) == 0u) // deterministic 50% spatial stride for whole frame speed
                push_px(0, ca, na, dv);
            if (m & 1u)
                push_px(1, ca, na, dv);
            if (m & 2u)
                push_px(2, ca, na, dv);
            if (m & 4u)
                push_px(3, ca, na, dv);
            if (m & 8u)
                push_px(4, ca, na, dv);
            if (m & 16u)
                push_px(5, ca, na, dv);
        }
    }

    const char* names[6] = {"whole", "edge_40px", "hud_12px", "small_16px", "menu_region", "menu_stroke"};
    Json out = Json::object();
    for (int idx = 0; idx < 6; ++idx) {
        auto& r = acc[idx];
        if (!r.count)
            continue;
        const double mae = r.sum_abs / double(r.count);
        const double mae_n = r.sum_abs_nocorr / double(r.count);
        const float p99 = fast_p99(r.sample_c);
        const float p99_n = fast_p99(r.sample_n);
        const double ben = (mae_n > 1e-9) ? 100.0 * (1.0 - mae / mae_n) : 0.0;
        const double ratio_mae = (mae_n > 1e-9) ? (mae / mae_n) : (mae <= 1e-9 ? 1.0 : 99.0);
        const double ratio_p99 = (p99_n > 1e-9) ? (double(p99) / double(p99_n)) : (p99 <= 1e-9 ? 1.0 : 99.0);
        out[names[idx]] = {
            {"mae", mae},
            {"mae_nocorr", mae_n},
            {"p99", p99},
            {"p99_nocorr", p99_n},
            {"max", r.max_abs},
            {"worst_glow", r.worst_glow},
            {"benefit_pct", ben},
            {"ratio_vs_none", ratio_mae},
            {"p99_ratio_vs_none", ratio_p99},
        };
    }
    return out;
}

Json update_flicker_seq(D3DContext& ctx,
                        const std::string& seq_group,
                        const std::string& arm,
                        const std::vector<__fp16>& cand,
                        const std::vector<__fp16>& fresh,
                        const std::vector<uint8_t>& masks,
                        int w,
                        int h,
                        float white) {
    const size_t total_px = size_t(w) * size_t(h);
    const size_t n_chan = total_px * 3;
    const float inv_w = 1.0f / std::max(1e-4f, white);
    const bool has_mask = masks.size() == total_px;

    if (ctx.active_seq_group != seq_group) {
        ctx.seq_prev_err.clear();
        ctx.active_seq_group = seq_group;
    }

    auto& prev = ctx.seq_prev_err[arm];
    const bool first_frame = prev.size() != n_chan;
    if (first_frame) {
        prev.resize(n_chan);
        for (size_t i = 0; i < total_px; ++i) {
            for (int c = 0; c < 3; ++c)
                prev[3 * i + c] = (float(cand[4 * i + c]) - float(fresh[4 * i + c])) * inv_w;
        }
        return {{"valid", false}};
    }

    double sum_all = 0.0, sum_hud = 0.0;
    size_t cnt_hud = 0;
    const size_t p99_stride = std::max<size_t>(1, n_chan / 180000);
    std::vector<float> samp;
    samp.reserve(190000);
    for (size_t i = 0; i < total_px; ++i) {
        const bool in_hud = has_mask && (masks[i] & 2u);
        for (int c = 0; c < 3; ++c) {
            const size_t j = 3 * i + c;
            const float cur = (float(cand[4 * i + c]) - float(fresh[4 * i + c])) * inv_w;
            const float df = std::fabs(cur - prev[j]);
            prev[j] = cur;
            sum_all += double(df);
            if ((j % p99_stride) == 0)
                samp.push_back(df);
            if (in_hud) {
                sum_hud += double(df);
                ++cnt_hud;
            }
        }
    }
    return {
        {"valid", true},
        {"mae", sum_all / double(n_chan)},
        {"p99", fast_p99(samp)},
        {"hud_mae", cnt_hud ? (sum_hud / double(cnt_hud)) : 0.0},
    };
}

void maybe_dump_crop(const Json& req, const std::string& arm, const std::vector<__fp16>& buf, int w) {
    if (!req.contains("crop") || !req.contains("crop_dir"))
        return;
    const std::string dir_str = req.at("crop_dir").get<std::string>();
    if (dir_str.empty())
        return;
    const auto& cr = req.at("crop");
    const int x0 = cr.at(0).get<int>(), y0 = cr.at(1).get<int>(), x1 = cr.at(2).get<int>(), y1 = cr.at(3).get<int>();
    if (x1 <= x0 || y1 <= y0)
        return;
    const int cw = x1 - x0, ch = y1 - y0;
    std::vector<float> crop(size_t(cw) * size_t(ch) * 3);
    for (int y = 0; y < ch; ++y) {
        const __fp16* row = buf.data() + (size_t(y0 + y) * size_t(w) + size_t(x0)) * 4;
        float* dst = crop.data() + size_t(y) * size_t(cw) * 3;
        for (int x = 0; x < cw; ++x) {
            dst[3 * x + 0] = float(row[4 * x + 0]);
            dst[3 * x + 1] = float(row[4 * x + 1]);
            dst[3 * x + 2] = float(row[4 * x + 2]);
        }
    }
    fs::create_directories(dir_str);
    write_f32_bin(fs::path(dir_str) / (arm + ".f32"), crop);
}

Json handle_eval(D3DContext& dc, const Json& req) {
    const int w = req.at("w").get<int>();
    const int h = req.at("h").get<int>();
    const float white = req.value("white", 2.0f);
    const int age_frames = req.at("age_frames").get<int>();
    const double age_ms = req.at("age_ms").get<double>();
    const double period_ms = req.at("period_ms").get<double>();
    const bool identity_age1 = req.at("identity_age1").get<bool>();
    const std::string seq_group = req.value("seq_group", "");
    const bool is_seq = !seq_group.empty();
    const double prev_stamp = req.value("prev_stamp_ms", 0.0);
    const double now_stamp = req.value("now_stamp_ms", 0.0);

    const auto base_now = read_bin<__fp16>(req.at("base_now_path").get<std::string>(), size_t(w) * size_t(h) * 4);
    std::vector<uint8_t> masks;
    const std::string mask_path = req.value("mask_path", "");
    if (!mask_path.empty())
        masks = read_bin<uint8_t>(mask_path, size_t(w) * size_t(h));

    const size_t g3 = size_t(D3DContext::GW2) * size_t(D3DContext::GH2) * 3;
    const auto fresh_proxy = read_bin<float>(req.at("fresh_proxy_path").get<std::string>(), g3);
    const auto fresh_edit = read_bin<float>(req.at("fresh_edit_path").get<std::string>(), g3);
    const auto edit_proxy = read_bin<float>(req.at("edit_proxy_path").get<std::string>(), g3);
    const auto edit_edit = read_bin<float>(req.at("edit_edit_path").get<std::string>(), g3);
    const auto last_proxy = read_bin<float>(req.at("last_proxy_path").get<std::string>(), g3);

    dc.upload_base(base_now.data(), w, h);

    // Populate compact_tex = current frame F_t proxy via GPU action=1
    dc.draw_pass(0, dc.compact_rtv.Get(), 1, Alignment{0, 0, 0, 0, 0, 0, 0, 0}, white, 1);
    if (req.value("upload_fresh_compact", false)) {
        // Override compact_tex grid2 slot [0..GW2, GH1..GH1+GH2] with exact area-proxy F_t
        // (matching production csProxy HEXEN_AREA_PROXY).
        std::vector<__fp16> fp16_fresh(size_t(D3DContext::GW2) * D3DContext::GH2 * 4);
        const size_t n_cells = size_t(D3DContext::GW2) * D3DContext::GH2;
        for (size_t i = 0; i < n_cells; ++i) {
            fp16_fresh[4 * i + 0] = __fp16(fresh_proxy[3 * i + 0]);
            fp16_fresh[4 * i + 1] = __fp16(fresh_proxy[3 * i + 1]);
            fp16_fresh[4 * i + 2] = __fp16(fresh_proxy[3 * i + 2]);
            fp16_fresh[4 * i + 3] = __fp16(1.0f);
        }
        D3D11_BOX box{0, UINT(D3DContext::GH1), 0, UINT(D3DContext::GW2), UINT(D3DContext::GH1 + D3DContext::GH2), 1};
        dc.ctx->UpdateSubresource(dc.compact_tex.Get(), 0, &box, fp16_fresh.data(), UINT(D3DContext::GW2 * 8), 0);
    }

    // 1. Fresh upper-bound arm (action=7, regional=2 HUD Guard, unit alpha)
    std::vector<__fp16> f_edit4;
    auto f_guide4 = D3DContext::pack_unmasked_grids(fresh_proxy, fresh_edit, f_edit4);
    dc.upload_grids(f_edit4.data(), f_guide4.data());
    dc.draw_pass(0, dc.out_rtv.Get(), 7, Alignment{0.f, 0.f, 1.35f, 1.f, 0, 0, 1, 2}, white, 1);
    const auto fresh_buf = dc.read_out();
    maybe_dump_crop(req, "fresh", fresh_buf, w);
    maybe_dump_crop(req, "none", base_now, w);

    Json arms_json = Json::object();
    Json flicker_json = Json::object();
    arms_json["none"] = compute_metrics_vs_fresh(base_now, fresh_buf, base_now, masks, w, h, white);
    if (is_seq)
        flicker_json["none"] = update_flicker_seq(dc, seq_group, "none", base_now, fresh_buf, masks, w, h, white);

    // 2. Shipping CPU realignment once, then dispatch GPU refineMotion + reconstruct per shader arm
    auto prep = dc.prepare_shipping_alignment(edit_proxy, edit_edit, last_proxy, identity_age1, age_ms, period_ms,
                                              is_seq, prev_stamp, now_stamp);
    if (prep.accept)
        dc.upload_grids(prep.packed_edit.data(), prep.packed_guide.data());

    const char* arm_names[3] = {"shipping", "wide8", "wide12"};
    for (int arm_idx = 0; arm_idx < 3; ++arm_idx) {
        int flow_nz = 0;
        std::vector<__fp16> cand;
        if (!prep.accept) {
            cand = base_now;
        } else {
            Alignment pose{float(prep.dx) + prep.sub_dx,
                           float(prep.dy) + prep.sub_dy,
                           1.35f * prep.weight,
                           prep.age_weight,
                           0,
                           0,
                           1,
                           3}; // regions=1 + hud=2
            dc.draw_pass(arm_idx, dc.flow_rtv.Get(), 2, pose, white, 1);
            flow_nz = dc.count_nonzero_flow();
            pose.regional = 7; // regions=1 + hud=2 + flow=4
            dc.draw_pass(arm_idx, dc.out_rtv.Get(), 7, pose, white, 1);
            cand = dc.read_out();
        }
        maybe_dump_crop(req, arm_names[arm_idx], cand, w);
        Json m = compute_metrics_vs_fresh(cand, fresh_buf, base_now, masks, w, h, white);
        m["cpu_accept"] = prep.accept;
        m["cpu_dx"] = prep.dx;
        m["cpu_dy"] = prep.dy;
        m["cpu_sub_dx"] = prep.sub_dx;
        m["cpu_sub_dy"] = prep.sub_dy;
        m["cpu_weight"] = prep.weight;
        m["age_weight"] = prep.age_weight;
        m["local_motion_blocks"] = prep.motion ? prep.motion->blocks() : 0;
        m["guard_cleared"] = (prep.accept && !prep.identity_match) ? dc.guard.cleared : 0;
        m["gpu_flow_nonzero"] = flow_nz;
        arms_json[arm_names[arm_idx]] = m;
        if (is_seq)
            flicker_json[arm_names[arm_idx]] =
                update_flicker_seq(dc, seq_group, arm_names[arm_idx], cand, fresh_buf, masks, w, h, white);
    }

    // 3. Optional full_D_hold control (Cand = P + (1 - a) * live)
    const std::string hold_path = req.value("hold_path", "");
    if (!hold_path.empty()) {
        const auto hold_pa = read_bin<__fp16>(hold_path, size_t(w) * size_t(h) * 4);
        std::vector<__fp16> cand_hold(size_t(w) * size_t(h) * 4);
        const size_t n_px = size_t(w) * size_t(h);
        for (size_t i = 0; i < n_px; ++i) {
            const float a = float(hold_pa[4 * i + 3]);
            const float om = 1.0f - a;
            cand_hold[4 * i + 0] = __fp16(float(hold_pa[4 * i + 0]) + om * float(base_now[4 * i + 0]));
            cand_hold[4 * i + 1] = __fp16(float(hold_pa[4 * i + 1]) + om * float(base_now[4 * i + 1]));
            cand_hold[4 * i + 2] = __fp16(float(hold_pa[4 * i + 2]) + om * float(base_now[4 * i + 2]));
            cand_hold[4 * i + 3] = __fp16(1.f);
        }
        maybe_dump_crop(req, "full_D_hold", cand_hold, w);
        arms_json["full_D_hold"] = compute_metrics_vs_fresh(cand_hold, fresh_buf, base_now, masks, w, h, white);
        if (is_seq)
            flicker_json["full_D_hold"] =
                update_flicker_seq(dc, seq_group, "full_D_hold", cand_hold, fresh_buf, masks, w, h, white);
    }

    Json rsp = {{"status", "ok"}, {"age_frames", age_frames}, {"arms", arms_json}};
    if (is_seq)
        rsp["flicker"] = flicker_json;
    return rsp;
}

Json run_bench_refine(int w, int h) {
    D3DContext dc;
    const float white = 2.0f;
    std::vector<__fp16> base_a(size_t(w) * size_t(h) * 4), base_b(size_t(w) * size_t(h) * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const float v1 = 0.2f + 0.5f * std::sin(0.05f * x) * std::cos(0.04f * y);
            const float v2 = 0.2f + 0.5f * std::sin(0.05f * (x + 24)) * std::cos(0.04f * (y + 16));
            const size_t k = (size_t(y) * size_t(w) + size_t(x)) * 4;
            for (int c = 0; c < 3; ++c) {
                base_a[k + c] = __fp16(v1 * (0.7f + 0.2f * c));
                base_b[k + c] = __fp16(v2 * (0.7f + 0.2f * c));
            }
            base_a[k + 3] = base_b[k + 3] = __fp16(1.f);
        }

    dc.upload_base(base_a.data(), w, h);
    dc.draw_pass(0, dc.compact_rtv.Get(), 1, Alignment{}, white, 1);
    const auto g_prev = dc.read_compact_g2();
    std::vector<float> zero_edit(g_prev.size(), 0.02f);
    std::vector<__fp16> pe4;
    auto pg4 = D3DContext::pack_unmasked_grids(g_prev, zero_edit, pe4);
    dc.upload_grids(pe4.data(), pg4.data());
    dc.upload_base(base_b.data(), w, h);
    dc.draw_pass(0, dc.compact_rtv.Get(), 1, Alignment{}, white, 1);

    D3D11_QUERY_DESC qd_dis{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    D3D11_QUERY_DESC qd_ts{D3D11_QUERY_TIMESTAMP, 0};
    ComPtr<ID3D11Query> q_dis, q_t0, q_t1, q_t2;
    hr_check(dc.dev->CreateQuery(&qd_dis, &q_dis), "q_dis");
    hr_check(dc.dev->CreateQuery(&qd_ts, &q_t0), "q_t0");
    hr_check(dc.dev->CreateQuery(&qd_ts, &q_t1), "q_t1");
    hr_check(dc.dev->CreateQuery(&qd_ts, &q_t2), "q_t2");

    auto stats_of = [](std::vector<double> v) {
        std::sort(v.begin(), v.end());
        double s = 0;
        for (double x : v) s += x;
        auto pct = [&](double p) { return v[std::min(v.size() - 1, size_t(std::ceil(p * double(v.size()))) - 1)]; };
        return Json{{"n", v.size()}, {"mean_ms", s / double(v.size())}, {"p50_ms", pct(0.50)}, {"p95_ms", pct(0.95)}};
    };

    const char* names[3] = {"shipping", "wide8", "wide12"};
    const int order[6] = {0, 1, 2, 2, 1, 0};
    std::array<std::vector<double>, 3> refine_ms, total_ms;
    Alignment pose_ref{0.f, 0.f, 1.35f, 1.f, 0, 0, 1, 3};
    Alignment pose_rec{0.f, 0.f, 1.35f, 1.f, 0, 0, 1, 7};

    // Stabilize GPU clocks before mirrored timing rounds
    for (int w_it = 0; w_it < 30; ++w_it) {
        dc.draw_pass(0, dc.flow_rtv.Get(), 2, pose_ref, white, 1);
        dc.draw_pass(0, dc.out_rtv.Get(), 7, pose_rec, white, 1);
    }
    dc.ctx->Flush();

    for (int oi = 0; oi < 6; ++oi) {
        const int idx = order[oi];
        for (int it = -5; it < 30; ++it) {
            dc.ctx->Begin(q_dis.Get());
            dc.ctx->End(q_t0.Get());
            dc.draw_pass(idx, dc.flow_rtv.Get(), 2, pose_ref, white, 1);
            dc.ctx->End(q_t1.Get());
            dc.draw_pass(idx, dc.out_rtv.Get(), 7, pose_rec, white, 1);
            dc.ctx->End(q_t2.Get());
            dc.ctx->End(q_dis.Get());
            dc.ctx->Flush();

            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dis{};
            UINT64 t0 = 0, t1 = 0, t2 = 0;
            while (dc.ctx->GetData(q_dis.Get(), &dis, sizeof(dis), 0) == S_FALSE) Sleep(0);
            while (dc.ctx->GetData(q_t0.Get(), &t0, sizeof(t0), 0) == S_FALSE) Sleep(0);
            while (dc.ctx->GetData(q_t1.Get(), &t1, sizeof(t1), 0) == S_FALSE) Sleep(0);
            while (dc.ctx->GetData(q_t2.Get(), &t2, sizeof(t2), 0) == S_FALSE) Sleep(0);
            if (it >= 0 && !dis.Disjoint && dis.Frequency > 0 && t2 >= t1 && t1 >= t0) {
                const double scale = 1000.0 / double(dis.Frequency);
                refine_ms[size_t(idx)].push_back(double(t1 - t0) * scale);
                total_ms[size_t(idx)].push_back(double(t2 - t0) * scale);
            }
        }
    }

    Json res = {{"resolution", {w, h}}, {"rounds", 2}, {"iters_per_round", 30}};
    Json arms = Json::object();
    for (int k = 0; k < 3; ++k)
        arms[names[k]] = {{"refine_ms", stats_of(refine_ms[size_t(k)])},
                          {"refine_plus_reconstruct_ms", stats_of(total_ms[size_t(k)])}};
    const double base_ref = arms["shipping"]["refine_ms"]["p50_ms"].get<double>();
    for (int k = 0; k < 3; ++k)
        arms[names[k]]["added_refine_p50_ms"] = arms[names[k]]["refine_ms"]["p50_ms"].get<double>() - base_ref;
    res["arms"] = arms;
    return res;
}

int run_self_test() {
    D3DContext dc;
    const float white = 2.0f;
    const int w = 640, h = 384;
    auto tex_val = [](int x, int y, int ch) {
        uint32_t hsh = uint32_t(x + 256) * 0x9772af31u + uint32_t(y + 256) * 0x7e31e2afu + uint32_t(ch) * 17u;
        hsh = (hsh ^ (hsh >> 16)) * 0x45789da1u;
        return 0.05f + 0.85f * float((hsh >> 24) & 0xFFu) / 255.0f;
    };

    std::vector<__fp16> img(size_t(w) * h * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const size_t k = (size_t(y) * w + x) * 4;
            img[k + 0] = __fp16(x < 40 ? -0.12f : tex_val(x, y, 0));
            img[k + 1] = __fp16(y < 32 ? 6.0f : tex_val(x, y, 1) * 0.8f);
            img[k + 2] = __fp16(tex_val(x, y, 2) * 0.6f);
            img[k + 3] = __fp16(1.f);
        }

    // 1. GPU action=1 (perceptRN) matches CPU downsample_proxy_rgba16f identically
    dc.upload_base(img.data(), w, h);
    dc.draw_pass(0, dc.compact_rtv.Get(), 1, Alignment{}, white, 1);
    const auto gpu_p = dc.read_compact_g2();
    std::vector<float> cpu_p;
    dc.engine.downsample_proxy_rgba16f(reinterpret_cast<const uint8_t*>(img.data()), w * 8, cpu_p, 1.f / white, dc.pool);
    size_t proxy_diffs = 0;
    for (size_t i = 0; i < cpu_p.size(); ++i)
        proxy_diffs += (gpu_p[i] != cpu_p[i]);
    if (proxy_diffs != 0)
        throw std::runtime_error("GPU proxy() vs CPU downsample_proxy_rgba16f mismatch: " + std::to_string(proxy_diffs));

    // 2. Zero-edit identity exactness (WCG negative + bright HDR)
    std::vector<float> zero_e(gpu_p.size(), 0.0f);
    std::vector<__fp16> pe4;
    auto pg4 = D3DContext::pack_unmasked_grids(gpu_p, zero_e, pe4);
    dc.upload_grids(pe4.data(), pg4.data());
    dc.draw_pass(0, dc.out_rtv.Get(), 7, Alignment{0.f, 0.f, 1.35f, 1.f, 0, 0, 1, 2}, white, 1);
    const auto zero_out = dc.read_out();
    if (zero_out != img)
        throw std::runtime_error("GPU zero-edit identity mismatch on WCG+HDR image");

    // 3. Fresh GPU vs CPU compose_edit_rgba16f parity (< 0.002 scRGB)
    std::vector<float> synth_e(gpu_p.size(), 0.04f);
    pg4 = D3DContext::pack_unmasked_grids(gpu_p, synth_e, pe4);
    dc.upload_grids(pe4.data(), pg4.data());
    dc.draw_pass(0, dc.out_rtv.Get(), 7, Alignment{0.f, 0.f, 1.35f, 1.f, 0, 0, 1, 2}, white, 1);
    const auto gpu_fresh = dc.read_out();
    std::vector<__fp16> cpu_fresh(img.size());
    overlay_extras::OverlayPostView post{};
    post.surface_lock = 1;
    post.hud_guard = 1;
    dc.engine.compose_edit_rgba16f(synth_e, gpu_p, reinterpret_cast<const uint8_t*>(img.data()), w * 8,
                                   reinterpret_cast<uint8_t*>(cpu_fresh.data()), w * 8, 255.f, 1.35f, true, 0, 0,
                                   hexen_hdr::HdrSurfaceParams::from_nits(white * 80.f), dc.pool, 0, &post);
    double max_parity_err = 0.0, max_rel_parity_err = 0.0;
    for (size_t i = 0; i < img.size(); ++i) {
        if ((i & 3u) == 3u)
            continue;
        const double cf = double(float(cpu_fresh[i]));
        const double abs_e = std::fabs(double(float(gpu_fresh[i])) - cf);
        max_parity_err = std::max(max_parity_err, abs_e);
        max_rel_parity_err = std::max(max_rel_parity_err, abs_e / std::max(double(white), std::fabs(cf)));
    }
    if (max_rel_parity_err >= 0.002)
        throw std::runtime_error("GPU fresh vs CPU relative parity exceeded 0.002: " + std::to_string(max_rel_parity_err));

    // 4. Same-frame shipping matches fresh
    auto prep0 = dc.prepare_shipping_alignment(gpu_p, synth_e, gpu_p, true, 0.0, 16.667, false, 0.0, 0.0);
    dc.upload_grids(prep0.packed_edit.data(), prep0.packed_guide.data());
    dc.draw_pass(0, dc.flow_rtv.Get(), 2, Alignment{0, 0, 1.35f, 1.f, 0, 0, 1, 3}, white, 1);
    dc.draw_pass(0, dc.out_rtv.Get(), 7, Alignment{0, 0, 1.35f, 1.f, 0, 0, 1, 7}, white, 1);
    const auto ship0 = dc.read_out();
    double max_same_err = 0.0;
    for (size_t i = 0; i < img.size(); ++i)
        max_same_err = std::max(max_same_err, std::fabs(double(float(ship0[i]) - float(gpu_fresh[i]))));
    if (max_same_err >= 1e-4)
        throw std::runtime_error("Same-frame shipping vs fresh mismatch: " + std::to_string(max_same_err));

    // 5. +6 grid cell object shift test: wide8 & wide12 beat shipping (+-4) inside refineMotion
    const int fit_w = dc.engine.fit_w();
    const int px_shift = int(std::lround(6.0 * double(w) / double(fit_w))); // exact +6 grid cells
    auto make_patch_scene = [&](int off_x, std::vector<__fp16>& out_img) {
        out_img.resize(size_t(w) * h * 4);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const bool in_p = (x >= 180 + off_x && x < 340 + off_x && y >= 96 && y < 288);
                const size_t k = (size_t(y) * w + x) * 4;
                if (in_p) {
                    const int lx = x - off_x;
                    out_img[k + 0] = __fp16(tex_val(lx * 3 + 17, y * 3 + 31, 0) * 1.4f);
                    out_img[k + 1] = __fp16(tex_val(lx * 3 + 17, y * 3 + 31, 1) * 1.1f);
                    out_img[k + 2] = __fp16(tex_val(lx * 3 + 17, y * 3 + 31, 2) * 0.9f);
                } else {
                    out_img[k + 0] = __fp16(0.25f);
                    out_img[k + 1] = __fp16(0.30f);
                    out_img[k + 2] = __fp16(0.35f);
                }
                out_img[k + 3] = __fp16(1.f);
            }
    };
    std::vector<__fp16> s0, s1;
    make_patch_scene(0, s0);
    make_patch_scene(px_shift, s1);

    dc.upload_base(s0.data(), w, h);
    dc.draw_pass(0, dc.compact_rtv.Get(), 1, Alignment{}, white, 1);
    const auto p0 = dc.read_compact_g2();
    dc.upload_base(s1.data(), w, h);
    dc.draw_pass(0, dc.compact_rtv.Get(), 1, Alignment{}, white, 1);
    const auto p1 = dc.read_compact_g2();

    std::vector<float> e0(p0.size(), 0.0f), e1(p1.size(), 0.0f);
    for (size_t i = 0; i < size_t(D3DContext::GW2) * D3DContext::GH2; ++i) {
        e0[3 * i + 0] = p0[3 * i + 0] > 0.35f ? 0.14f : 0.0f;
        e0[3 * i + 2] = p0[3 * i + 0] > 0.35f ? -0.06f : 0.0f;
        e1[3 * i + 0] = p1[3 * i + 0] > 0.35f ? 0.14f : 0.0f;
        e1[3 * i + 2] = p1[3 * i + 0] > 0.35f ? -0.06f : 0.0f;
    }

    auto f1g = D3DContext::pack_unmasked_grids(p1, e1, pe4);
    dc.upload_grids(pe4.data(), f1g.data());
    dc.draw_pass(0, dc.out_rtv.Get(), 7, Alignment{0, 0, 1.35f, 1.f, 0, 0, 1, 2}, white, 1);
    const auto fresh_patch = dc.read_out();

    auto p_ship = dc.prepare_shipping_alignment(p0, e0, p0, true, 16.67, 16.67, false, 0, 0);
    dc.upload_grids(p_ship.packed_edit.data(), p_ship.packed_guide.data());
    double mae_patch[3]{};
    int nz_patch[3]{};
    for (int arm_idx = 0; arm_idx < 3; ++arm_idx) {
        dc.draw_pass(arm_idx, dc.flow_rtv.Get(), 2, Alignment{0, 0, 1.35f, 1.f, 0, 0, 1, 3}, white, 1);
        nz_patch[arm_idx] = dc.count_nonzero_flow();
        dc.draw_pass(arm_idx, dc.out_rtv.Get(), 7, Alignment{0, 0, 1.35f, 1.f, 0, 0, 1, 7}, white, 1);
        const auto cand = dc.read_out();
        double s = 0.0;
        for (size_t i = 0; i < cand.size(); ++i)
            if ((i & 3u) != 3u)
                s += std::fabs(double(float(cand[i]) - float(fresh_patch[i])));
        mae_patch[arm_idx] = s / double(size_t(w) * h * 3);
    }
    if (nz_patch[1] == 0 || nz_patch[2] == 0 || !(mae_patch[1] < mae_patch[0]) || !(mae_patch[2] < mae_patch[0])) {
        throw std::runtime_error("wide8/wide12 failed to outperform shipping on 6-cell object shift: mae=[" +
                                 std::to_string(mae_patch[0]) + "," + std::to_string(mae_patch[1]) + "," +
                                 std::to_string(mae_patch[2]) + "] nz=[" + std::to_string(nz_patch[0]) + "," +
                                 std::to_string(nz_patch[1]) + "," + std::to_string(nz_patch[2]) + "]");
    }

    // 6. Age=1 hard-cut GPU mismatch suppression check (p99 <= 1.25x none)
    std::vector<__fp16> cut_pre(size_t(w) * h * 4), cut_post(size_t(w) * h * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const size_t k = (size_t(y) * w + x) * 4;
            cut_pre[k + 0] = __fp16(1.2f);
            cut_pre[k + 1] = __fp16(0.9f);
            cut_pre[k + 2] = __fp16(0.4f);
            cut_post[k + 0] = __fp16(0.05f);
            cut_post[k + 1] = __fp16(0.15f);
            cut_post[k + 2] = __fp16(0.45f);
            cut_pre[k + 3] = cut_post[k + 3] = __fp16(1.f);
        }
    dc.upload_base(cut_pre.data(), w, h);
    dc.draw_pass(0, dc.compact_rtv.Get(), 1, Alignment{}, white, 1);
    const auto cp0 = dc.read_compact_g2();
    std::vector<float> ce0(cp0.size(), 0.12f);

    dc.upload_base(cut_post.data(), w, h);
    dc.draw_pass(0, dc.compact_rtv.Get(), 1, Alignment{}, white, 1);
    const auto cp1 = dc.read_compact_g2();
    std::vector<float> ce1(cp1.size(), -0.02f);

    auto fcg = D3DContext::pack_unmasked_grids(cp1, ce1, pe4);
    dc.upload_grids(pe4.data(), fcg.data());
    dc.draw_pass(0, dc.out_rtv.Get(), 7, Alignment{0, 0, 1.35f, 1.f, 0, 0, 1, 2}, white, 1);
    const auto cut_fresh = dc.read_out();

    auto p_cut = dc.prepare_shipping_alignment(cp0, ce0, cp0, true, 16.67, 16.67, false, 0, 0);
    dc.upload_grids(p_cut.packed_edit.data(), p_cut.packed_guide.data());
    dc.draw_pass(0, dc.flow_rtv.Get(), 2, Alignment{0, 0, 1.35f, 1.f, 0, 0, 1, 3}, white, 1);
    dc.draw_pass(0, dc.out_rtv.Get(), 7, Alignment{0, 0, 1.35f, 1.f, 0, 0, 1, 7}, white, 1);
    const auto cut_ship = dc.read_out();
    const Json cut_m = compute_metrics_vs_fresh(cut_ship, cut_fresh, cut_post, {}, w, h, white);
    const double cut_p99_ratio = cut_m["whole"]["p99_ratio_vs_none"].get<double>();
    if (cut_p99_ratio > 1.25)
        throw std::runtime_error("Age=1 hard cut p99 exceeded 1.25x none: " + std::to_string(cut_p99_ratio));

    std::cout << Json{{"status", "ok"},
                      {"proxy_diffs", proxy_diffs},
                      {"max_parity_err", max_parity_err},
                      {"max_same_err", max_same_err},
                      {"patch_mae", {mae_patch[0], mae_patch[1], mae_patch[2]}},
                      {"patch_flow_nz", {nz_patch[0], nz_patch[1], nz_patch[2]}},
                      {"age1_cut_p99_ratio", cut_p99_ratio}}
                     .dump(2)
              << std::endl;
    return 0;
}

} // namespace

int main(int argc, char** argv) try {
    if (argc >= 2 && std::string(argv[1]) == "--self-test")
        return run_self_test();
    if (argc >= 2 && std::string(argv[1]) == "--bench-refine") {
        int w = 2880, h = 1800;
        for (int i = 2; i + 1 < argc; ++i) {
            if (std::string(argv[i]) == "--w") w = std::stoi(argv[++i]);
            else if (std::string(argv[i]) == "--h") h = std::stoi(argv[++i]);
        }
        std::cout << run_bench_refine(w, h).dump(2) << std::endl;
        return 0;
    }
    if (argc >= 2 && std::string(argv[1]) == "--server") {
        D3DContext dc;
        std::string line;
        while (std::getline(std::cin, line)) {
            if (line.empty())
                continue;
            const Json req = Json::parse(line);
            const std::string op = req.at("op").get<std::string>();
            if (op == "quit") {
                std::cout << "{\"status\":\"bye\"}" << std::endl;
                break;
            }
            if (op == "eval") {
                std::cout << handle_eval(dc, req).dump() << std::endl;
            } else {
                throw std::runtime_error("Unknown op: " + op);
            }
        }
        return 0;
    }
    std::cerr << "Usage: realign_replay --self-test | --bench-refine [--w W --h H] | --server\n";
    return 2;
} catch (const std::exception& e) {
    std::cerr << "ERROR: " << e.what() << "\n";
    return 1;
}
