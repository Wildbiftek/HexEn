#pragma once
#include <d3dcompiler.h>
#include "hybrid_shader.hpp"
#include "effect_cadence.hpp"

// Include in the player after the DXGI/WinRT helpers. The capture thread
// alone owns the immediate context and all resources in this object.
struct HybridStats {
    uint64_t frames = 0, submitted = 0, mapped = 0, skipped = 0, stale = 0, unedited = 0;
    uint64_t offers = 0, duplicate = 0, regional = 0, blocked = 0, masked = 0, copies = 0;
    uint64_t checked = 0, mismatches = 0, samples = 0, fallback = 0;
    uint64_t deferred=0, predicted=0, reused=0, settled=0, refinements=0;
    float worst = 0;
    uint64_t faded=0, refined=0, phase_fits=0;
    uint64_t early_offers=0, early_wakes=0;
    std::string reason;
    Json report() const {
        return {{"frames", frames},
                {"submitted", submitted},
                {"mapped", mapped},
                {"skipped", skipped},
                {"stale", stale},
                {"faded", faded},
                {"unedited", unedited},
                {"offers", offers},
                {"deferred",deferred},{"predicted",predicted},{"reused",reused},
                {"settled",settled},{"gpu_refinements",refinements},
                {"early_offers", early_offers},
                {"early_wakes", early_wakes},
                {"duplicate", duplicate},
                {"regional_recoveries", regional},
                {"pan_refinements", refined},
                {"pan_phase_fits", phase_fits},
                {"regional_rejects", blocked},
                {"masked_cells", masked},
                {"local_copies", copies},
                {"checked_pairs", checked},
                {"different", mismatches},
                {"samples", samples},
                {"max_abs_error", worst},
                {"cpu_frames", fallback},
                {"reason", reason}};
    }
};

struct LiveHybrid {
    using Tex = ComPtr<ID3D11Texture2D>;
    using View = ComPtr<ID3D11ShaderResourceView>;
    using Target = ComPtr<ID3D11RenderTargetView>;
    static constexpr auto format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    struct Slot {
        Tex input, control;
        ComPtr<ID3D11Query> event;
        double stamp = 0, lead = -1;
    };
    struct Settings {
        int width, height, out_width, out_height, action, hdr;
        float white;
        int rounded;
    };
    struct Alignment {
        float dx, dy, gain, age;
        int cx, cy, lock, regional;
    };
    struct Grid {
        Tex texture;
        View view;
        std::vector<__fp16> data;
    };
    ID3D11Device* device;
    ID3D11DeviceContext* ctx;
    HybridStats& stats;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Buffer> params, alignment;
    Tex compact, owned, flow;
    Target flow_target;
    View flow_view;
    double sampled_at=0;
    Target compact_target;
    View compact_view, owned_view, source;
    Grid guide, edit;
    Slot ring[3];
    ComPtr<IDXGIDevice2> wake_queue;
    HANDLE wake = nullptr;
    void enable_wake() {
        if (!wake && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&wake_queue))))
            wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    ~LiveHybrid() { if (wake) CloseHandle(wake); }
    LiveHybrid(const LiveHybrid&) = delete;
    LiveHybrid& operator=(const LiveHybrid&) = delete;
    hexen::RegionGuard guard;
    hexen::EffectClock cadence;
    hexen::EffectPredictor predictor;
    double predicted_at=0, uploaded_prediction=0;
    const std::vector<float>* generated=nullptr;
    bool awaiting_settle=false;
    std::vector<float> first, second, check1, check2;
    int width = 0, height = 0, cx = 0, cy = 0, preset = -1, family = -1;
    uint64_t generation = 0;
    float white = 0;
    bool verify = false, ready = false, offered = false;
    double last = 0, lead = -1, stable_since = 0;
    double uploaded = 0;
    bool was_local = false;
    double last_mask_stamp = 0;

    Tex texture(int w, int h, UINT binding = 0) {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = w;
        d.Height = h;
        d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
        d.Format = format;
        d.BindFlags = binding;
        if (!binding) {
            d.Usage = D3D11_USAGE_STAGING;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        }
        Tex t;
        hr_check(device->CreateTexture2D(&d, nullptr, &t), "Hybrid texture");
        return t;
    }
    void init_grid(Grid& grid) {
        grid.texture = texture(384, 224, D3D11_BIND_SHADER_RESOURCE);
        hr_check(device->CreateShaderResourceView(grid.texture.Get(), nullptr, &grid.view), "Hybrid grid");
        grid.data.resize(384 * 224 * 4);
    }
    struct Shaders {
        ComPtr<ID3D11VertexShader> vs;
        ComPtr<ID3D11PixelShader> ps;
    };
    void compile_shaders() {
        // Leave the CPU player usable on systems without the shader compiler.
        HMODULE dll = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll)
            throw std::runtime_error("No system D3DCompiler 47");
        struct Release {
            HMODULE h;
            ~Release() { FreeLibrary(h); }
        } release{dll};
        auto compile = reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(dll, "D3DCompile"));
        if (!compile)
            throw std::runtime_error("No D3DCompile");
        auto build = [&](const char* entry, const char* profile) {
            D3D_SHADER_MACRO defines[] = {{"HEXEN_LIVE", "1"}, {nullptr, nullptr}};
            ComPtr<ID3DBlob> shader, error;
            HRESULT hr = compile(
                hexen::gpu::shaders, sizeof(hexen::gpu::shaders) - 1, nullptr, defines, nullptr, entry, profile,
                D3DCOMPILE_IEEE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &shader, &error);
            if (FAILED(hr) && error)
                throw std::runtime_error((char*)error->GetBufferPointer());
            hr_check(hr, "Hybrid shader compile");
            return shader;
        };
        auto v = build("vs", "vs_5_0"), p = build("ps", "ps_5_0");
        hr_check(device->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &vs),
                 "Hybrid VS");
        hr_check(device->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &ps),
                 "Hybrid PS");
    }
    LiveHybrid(ID3D11Device* dev, ID3D11DeviceContext* c, HybridStats& counters, bool check, Shaders* cache=nullptr)
        : device(dev), ctx(c), stats(counters), verify(check) {
        if (cache && cache->vs && cache->ps) {
            vs=cache->vs;
            ps=cache->ps;
        } else {
            compile_shaders();
            if (cache) *cache={vs,ps};
        }
        static_assert(sizeof(Settings) == 32 && sizeof(Alignment) == 32);
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = 32;
        b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        hr_check(device->CreateBuffer(&b, nullptr, &params), "Hybrid parameters");
        hr_check(device->CreateBuffer(&b, nullptr, &alignment), "Hybrid alignment");
        compact = texture(384, 416, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        hr_check(device->CreateRenderTargetView(compact.Get(), nullptr, &compact_target),
                 "Hybrid proxy target");
        hr_check(device->CreateShaderResourceView(compact.Get(), nullptr, &compact_view), "Hybrid proxy SRV");
        flow = texture(24,14,D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        hr_check(device->CreateRenderTargetView(flow.Get(),nullptr,&flow_target),"Hybrid motion target");
        hr_check(device->CreateShaderResourceView(flow.Get(),nullptr,&flow_view),"Hybrid motion view");
        init_grid(guide);
        init_grid(edit);
        for (auto& slot : ring) {
            slot.input = texture(384, 416);
            D3D11_QUERY_DESC desc{D3D11_QUERY_EVENT, 0};
            hr_check(device->CreateQuery(&desc, &slot.event), "Hybrid readiness");
        }
        first.resize(320 * 192 * 3);
        second.resize(384 * 224 * 3);
    }
    bool matches(int w, int h, int x, int y, int index, int model, uint64_t gen, float scale) const {
        return width == w && height == h && x == cx && y == cy && preset == index && family == model &&
               gen == generation && white == scale;
    }
    void configure(int w, int h, int x, int y, int index, int model, uint64_t gen, float scale) {
        width = w;
        height = h;
        cx = x;
        cy = y;
        preset = index;
        family = model;
        generation = gen;
        white = scale;
        last = uploaded = last_mask_stamp = 0;
        offered = ready = awaiting_settle = false;
        cadence={}; predictor.clear();
        generated=nullptr;
        sampled_at=stable_since=uploaded_prediction=predicted_at=0;
        owned.Reset();
        owned_view.Reset();
        for (auto& slot : ring) {
            slot.stamp = 0;
            if (verify)
                slot.control = texture(w, h);
        }
    }
    void draw(Target& target, int action, Alignment a) {
        int w = action == 1 ? 384 : width, h = action == 1 ? 416 : height;
        if (action==2) { w=24; h=14; }
        Settings s{width, height, w, h, action, 1, white, 1};
        ctx->UpdateSubresource(params.Get(), 0, nullptr, &s, 0, 0);
        ctx->UpdateSubresource(alignment.Get(), 0, nullptr, &a, 0, 0);
        ID3D11Buffer* cb[] = {params.Get(), alignment.Get()};
        ctx->PSSetConstantBuffers(0, 2, cb);
        ctx->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
        D3D11_VIEWPORT vp{0, 0, float(w), float(h + (action == 1 || action == 2 ? 0 : 2)), 0, 1};
        ctx->RSSetViewports(1, &vp);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs.Get(), nullptr, 0);
        ctx->PSSetShader(ps.Get(), nullptr, 0);
        ID3D11ShaderResourceView* inputs[] = {source.Get(), edit.view.Get(), guide.view.Get(),
                                              action == 1 ? nullptr : compact_view.Get(),
                                              action == 7 ? flow_view.Get() : nullptr};
        ctx->PSSetShaderResources(0, 5, inputs);
        ctx->Draw(3, 0);
        ID3D11ShaderResourceView* clear[5]{};
        ctx->PSSetShaderResources(0, 5, clear);
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
    }
    void sample(ID3D11Texture2D* input, double stamp, double capture_lead) {
        sampled_at=stamp;
        source.Reset();
        D3D11_TEXTURE2D_DESC desc{};
        input->GetDesc(&desc);
        D3D11_BOX box{UINT(cx), UINT(cy), 0, UINT(cx + width), UINT(cy + height), 1};
        if (!(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) ||
            FAILED(device->CreateShaderResourceView(input, nullptr, &source))) {
            if (!owned) {
                owned = texture(width, height, D3D11_BIND_SHADER_RESOURCE);
                hr_check(device->CreateShaderResourceView(owned.Get(), nullptr, &owned_view),
                         "Hybrid source view");
            }
            ctx->CopySubresourceRegion(owned.Get(), 0, 0, 0, 0, input, 0, &box);
            source = owned_view;
            ++stats.copies;
        }
        bool cropped = source.Get() == owned_view.Get();
        draw(compact_target, 1, {0, 0, 0, 0, cropped ? 0 : cx, cropped ? 0 : cy, 0, 0});
        for (auto& slot : ring)
            if (!slot.stamp) {
                ctx->CopyResource(slot.input.Get(), compact.Get());
                if (verify)
                    ctx->CopySubresourceRegion(slot.control.Get(), 0, 0, 0, 0, input, 0, &box);
                ctx->End(slot.event.Get());
                // This event is just a hint. A late notification can never
                // authorize a map, which still requires the slot's query.
                if (wake && wake_queue && FAILED(wake_queue->EnqueueSetEvent(wake)))
                    wake_queue.Reset();
                slot.stamp = stamp;
                slot.lead = capture_lead;
                ++stats.submitted;
                return;
            }
        ++stats.skipped;
    }
    // Nonblocking, newest-ready handoff. Discard earlier completions only
    // after the current slot is mapped. Leave late slots alone.
    bool poll(universal_teacher::UniversalTeacherEngine& a, universal_teacher::UniversalTeacherEngine& b,
              returnal_fast::ThreadPool& pool, hexen::Rate rate=hexen::Rate::Full,double work=0) {
        Slot* found = nullptr;
        for (auto& slot : ring)
            if (slot.stamp) {
                auto hr = ctx->GetData(slot.event.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
                hr_check(hr, "Hybrid slot query");
                if (hr == S_OK && (!found || slot.stamp > found->stamp))
                    found = &slot;
            }
        if (!found)
            return false;
        D3D11_MAPPED_SUBRESOURCE m{};
        auto hr = ctx->Map(found->input.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
            return false;
        hr_check(hr, "Hybrid proxy map");
        // The packed proxy is RGBA16F, the QNN frontend expects interleaved
        // RGB float values. The first and second grid pitches need not match.
        bool same = ready;
        float change=0;
        if (ready && rate!=hexen::Rate::Full) {
            // Read only from the mapped texture. Never write combined memory.
            int n=0;
            for (int y=4;y<224;y+=9) {
                auto src=(const __fp16*)((const BYTE*)m.pData+(192+y)*m.RowPitch);
                for(int x=4+y%5;x<384;x+=11) {
                    auto old=second.data()+3*(384*y+x);
                    float diff=0;
                    for(int k=0;k<3;++k) diff+=std::abs(old[k]-float(src[x*4+k]));
                    change+=std::min(.5f,diff);
                    ++n;
                }
            }
            change/=n;
        }
        for (int y = 0; y < 416; ++y) {
            int w = y < 192 ? 320 : 384;
            const auto* p = (const __fp16*)((const BYTE*)m.pData + y * m.RowPitch);
            auto* q = y < 192 ? first.data() + y * 320 * 3 : second.data() + (y - 192) * 384 * 3;
            for (int x = 0; x < w; x += 8) {
                auto v = vld4q_f16(p + 4 * x);
                for (int half = 0; half < 2; ++half) {
                    float32x4x3_t rgb;
                    for (int k = 0; k < 3; ++k)
                        rgb.val[k] = vcvt_f32_f16(half ? vget_high_f16(v.val[k]) : vget_low_f16(v.val[k]));
                    auto dst = q + 3 * x + half * 12;
                    if (same) {
                        auto old = vld3q_f32(dst);
                        auto equal = vceqq_f32(old.val[0], rgb.val[0]);
                        for (int k = 1; k < 3; ++k)
                            equal = vandq_u32(equal, vceqq_f32(old.val[k], rgb.val[k]));
                        same = vminvq_u32(equal) != 0;
                    }
                    vst3q_f32(dst, rgb);
                }
            }
        }
        ctx->Unmap(found->input.Get(), 0);
        if (verify) {
            auto status = ctx->Map(found->control.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
            hr_check(status, "Hybrid control map");
            a.downsample_proxy_pair_rgba16f((const BYTE*)m.pData, m.RowPitch, check1, b, check2, 1.f / white,
                                            pool);
            ctx->Unmap(found->control.Get(), 0);
            auto compare = [&](const auto& lhs, const auto& rhs) {
                if (lhs.size() != rhs.size())
                    throw std::runtime_error("Hybrid grid mismatch");
                for (size_t i = 0; i < lhs.size(); ++i) {
                    stats.mismatches += lhs[i] != rhs[i];
                    ++stats.samples;
                    stats.worst = std::max(stats.worst, std::abs(lhs[i] - rhs[i]));
                }
            };
            compare(first, check1);
            compare(second, check2);
            ++stats.checked;
        }
        last = found->stamp;
        lead = found->lead;
        for (auto& slot : ring)
            if (slot.stamp && slot.stamp <= last)
                slot.stamp = 0;
        ready = true;
        ++stats.mapped;
        if (!same || rate!=cadence.mode) {
            if (!same) stable_since=last;
            offered=!cadence.take(last,change,rate,work);
            awaiting_settle=offered;
            if (cadence.reset_at==last) predictor.clear();
            if (offered) ++stats.deferred;
        } else {
            ++stats.duplicate;
            // A stopped camera may have landed on a skipped image. Offer it once.
            if (awaiting_settle && last-stable_since>=45) {
                cadence.urgent=true;
                offered=!cadence.take(last,0,rate,work);
                awaiting_settle=false;
                ++stats.settled;
            }
        }
        return true;
    }
    template <class Match>
    void finish(ID3D11Texture2D* back, const universal_teacher::PublishedEffect* effect, Match& match,
                float strength, int lock, bool regions, bool hud, double now, double period,
                double work=0, bool local_motion=false, Target target={}) {
        if (!target)
            hr_check(device->CreateRenderTargetView(back, nullptr, &target), "Hybrid output");
        float age_weight = 1.f;
        if (match.accept && effect && effect->capture_ms>=cadence.cut_at) {
            age_weight=hexen::hybrid_age_weight(now-effect->capture_ms,now-last,period,work,
                effect->capture_ms>=stable_since,regions && local_motion);
            if (age_weight<=0) {
                match.accept = false;
                ++stats.stale;
            } else if (age_weight<1) ++stats.faded;
        } else
            match.accept = false;
        if (match.accept) {
            auto row = [&](int y, bool colors) {
                auto p = colors ? effect->proxy.data() : (generated ? generated->data() : effect->edit.data());
                return match.motion ? match.motion->row(p, y, 384 * 3, colors) : p + y * 384 * 3;
            };
            if (regions) {
                if (!guard.build([&](int y) { return row(y, true); }, second.data(), 384, 224, match.dx,
                                 match.dy)) {
                    match.accept = false;
                    ++stats.blocked;
                }
                stats.masked += guard.cleared;
            }
            if (match.accept && ((regions && last_mask_stamp != stable_since) || match.motion || was_local ||
                                 uploaded_prediction!=predicted_at || uploaded != effect->capture_ms)) {
                for (int y = 0; y < 224; ++y) {
                    auto e = row(y, false), g = row(y, true);
                    for (int x = 0; x < 384; x += 4) {
                        int pos = y * 384 + x;
                        auto ed = vld3q_f32(e + 3 * x);
                        auto gd = vld3q_f32(g + 3 * x);
                        float16x4x4_t a{}, b{};
                        for (int k = 0; k < 3; ++k) {
                            a.val[k] = vcvt_f16_f32(ed.val[k]);
                            b.val[k] = vcvt_f16_f32(gd.val[k]);
                        }
                        b.val[3] = regions ? guard.alpha(pos) : vdup_n_f16(1.f);
                        vst4_f16(edit.data.data() + 4 * pos, a);
                        vst4_f16(guide.data.data() + 4 * pos, b);
                    }
                }
                ctx->UpdateSubresource(edit.texture.Get(), 0, nullptr, edit.data.data(), 384 * 8, 0);
                ctx->UpdateSubresource(guide.texture.Get(), 0, nullptr, guide.data.data(), 384 * 8, 0);
                uploaded_prediction=predicted_at;
                uploaded = effect->capture_ms;
                was_local = match.motion != nullptr;
                last_mask_stamp = stable_since;
            }
        }
        if (!match.accept) {
            ++stats.unedited;
            if (effect && cadence.mode!=hexen::Rate::Full) cadence.urgent=true;
        } else if (generated) ++stats.predicted;
        else if (effect->capture_ms<stable_since) ++stats.reused;
        bool cropped = source.Get() == owned_view.Get();
        Alignment pose{float(match.dx)+match.sub_dx,float(match.dy)+match.sub_dy,strength*match.weight,
                       age_weight,cropped?0:cx,cropped?0:cy,lock,int(regions)+2*int(hud)};
        if (match.accept && regions && local_motion && sampled_at>last) {
            ++stats.refinements;
            draw(flow_target,2,pose);
            pose.regional |= 4;
        }
        draw(target, match.accept ? 7 : 0, pose);
        generated=nullptr;
        predicted_at=0;
        source.Reset();
        ++stats.frames;
    }
};
