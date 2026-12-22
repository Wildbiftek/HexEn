#pragma once
#include <d3dcompiler.h>
#include "hybrid_shader.hpp"
#include "effect_cadence.hpp"

// Include in the player after the DXGI/WinRT helpers. The capture thread
// alone owns the immediate context and all resources in this object.
#include "dx12_hybrid.hpp"
struct HybridStats {
    hexen::ProxyRouter::Stats balance;
    hexen::FinalDrawPolicy::Stats final_draw;
    hexen::SubmissionWindow::Stats window;
    Dx12QueueTrace::Rows queue_rows;
    // QPC milliseconds: stable WGC callback (zero if ambiguous), drain
    // start/end and CPU Present. No additional GPU work for these clocks.
    std::vector<std::array<double,4>> capture_clock;
    double seen_callback=0, slot_work_ms=0;
    uint64_t slot_checks=0, slot_wakes=0, slot_prepared=0, slot_offers=0;
    uint64_t staged_pairs=0, staged_used=0;
    int queue_priority=0;
    bool isolated=false;
    int capture_priority=0;
    uint64_t blits=0,plain_draws=0,proxy_only=0;
    uint64_t overlap_frames=0, dx12_frames=0, dx12_bytes=0, dx12_pressure=0, direct_inputs=0;
    uint64_t frames = 0, submitted = 0, mapped = 0, skipped = 0, stale = 0, unedited = 0;
    uint64_t offers = 0, duplicate = 0, regional = 0, blocked = 0, masked = 0, copies = 0;
    uint64_t checked = 0, mismatches = 0, samples = 0, fallback = 0;
    uint64_t deferred=0, predicted=0, reused=0, settled=0, refinements=0;
    float worst = 0;
    uint64_t camera_attempts=0,camera_fits=0;
    uint64_t faded=0, refined=0, phase_fits=0;
    uint64_t early_offers=0, early_wakes=0;
    std::string reason;
    Json report() const {
        return {{"dx12_queue_ms",queue_rows},{"dx12_priority",queue_priority},
                {"final_draw",{{"standard",final_draw.standard},{"specialized",final_draw.specialized},
                               {"entries",final_draw.entries},{"exits",final_draw.exits}}},
                {"balance",{{"graphics",balance.graphics},{"compute",balance.compute},
                            {"trials",balance.trials},{"kept",balance.kept},{"rejected",balance.rejected},
                            {"quiet",balance.quiet},{"slow",balance.slow},{"resets",balance.resets},
                            {"no_gain",balance.no_gain},{"lost_cadence",balance.lost_cadence},
                            {"extensions",balance.extensions},{"held",balance.held},{"max_hold",balance.max_hold},
                            {"forecasts",balance.forecasts},{"pressure",balance.pressure},{"hits",balance.hits},
                            {"late_slots",balance.late_slots},{"withheld",balance.withheld},
                            {"timeout_exits",balance.timeout_exits},{"initial_wait_ms",balance.initial_wait},
                            {"initial_period_ms",balance.initial_period},
                            {"unavailable",balance.unavailable},{"observations",balance.observations},
                            {"wait_ms",balance.wait_ms}}},
                {"isolated_queue",isolated},{"capture_queue_priority",capture_priority},
                {"blits",blits},{"plain_draws",plain_draws},{"proxy_only",proxy_only},
                {"capture_clock_ms",capture_clock},{"slot_checks",slot_checks},{"slot_wakes",slot_wakes},
                {"staged_pairs",staged_pairs},{"staged_used",staged_used},
                {"slot_prepared",slot_prepared},{"slot_offers",slot_offers},{"slot_work_ms",slot_work_ms},
                {"submission",{{"checks",window.checks},{"pending",window.pending},{"hot",window.hot},
                               {"delayed",window.delayed},{"splits",window.splits},{"misses",window.misses},
                               {"total_ms",window.total_ms},{"max_ms",window.max_ms}}},
                {"dx12_frames",dx12_frames},{"dx12_input_bytes",dx12_bytes},{"direct_inputs",direct_inputs},{"dx12_busy",dx12_pressure},{"frames", frames},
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
                {"pan_phase_fits", phase_fits},{"camera_attempts",camera_attempts},{"camera_fits",camera_fits},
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
    DXGI_FORMAT output_fmt = format;
    int grid1_w = 320, grid1_h = 192, grid2_w = 384, grid2_h = 224;
    int compact_w = 384, compact_h = 416, flow_w = 24, flow_h = 14;
    bool has_first() const { return grid1_w > 0 && grid1_h > 0; }
    bool is_hdr() const { return output_fmt == DXGI_FORMAT_R16G16B16A16_FLOAT; }
    bool matches_layout(int g1w, int g1h, int g2w, int g2h, DXGI_FORMAT fmt) const {
        return grid1_w == g1w && grid1_h == g1h && grid2_w == g2w && grid2_h == g2h && output_fmt == fmt;
    }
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
    Dx12Hybrid* dx=nullptr;
    ID3D11Device* device;
    ID3D11DeviceContext* ctx;
    HybridStats& stats;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Buffer> params, alignment, grid_view;
    Tex compact, owned, flow;
    Target flow_target;
    View flow_view;
    double sampled_at=0,dx_lead=-1;
    bool capture(ID3D11Texture2D* input,double stamp,double capture_lead,Dx12Hybrid::Lease* lease=nullptr) {
        if(!dx) { sample(input,stamp,capture_lead); return true; }
        if(!dx->begin(input,cx,cy,lease)) {++stats.dx12_pressure;return false;}
        // Discard unread history only for the retired slot we just acquired.
        ring[dx->pending].stamp=0;
        if(dx->split_proxy)
            dx->render(nullptr,Settings{width,height,width,height,0,is_hdr()?1:0,is_hdr()?white:1.f,1},
                       Alignment{},false,false,nullptr,nullptr,true);
        sampled_at=stamp;
        dx_lead=capture_lead;
        if (dx->interop) ++stats.direct_inputs;
        else {
            ++stats.copies;
            stats.dx12_bytes+=uint64_t(width)*height*(is_hdr()?8u:4u);
        }
        return true;
    }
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
    std::vector<float> first, second, check1, check2, tune_scratch;
    hexen::ProxyStage staged;
    int width = 0, height = 0, cx = 0, cy = 0, preset = -1, family = -1;
    uint64_t generation = 0, grid_version = 0;
    overlay_extras::ImageTuning uploaded_image{};
    float white = 0;
    bool verify = false, ready = false, offered = false;
    double last = 0, lead = -1, stable_since = 0;
    double uploaded = 0;
    bool was_local = false;
    double last_mask_stamp = 0;

    Tex texture(int w, int h, UINT binding = 0, DXGI_FORMAT fmt = format) {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = w;
        d.Height = h;
        d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
        d.Format = fmt;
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
        grid.texture = texture(grid2_w, grid2_h, D3D11_BIND_SHADER_RESOURCE);
        hr_check(device->CreateShaderResourceView(grid.texture.Get(), nullptr, &grid.view), "Hybrid grid");
        grid.data.resize(size_t(grid2_w) * grid2_h * 4);
    }
    struct Shaders {
        ComPtr<ID3D11VertexShader> vs;
        ComPtr<ID3D11PixelShader> ps;
    };
    static std::pair<ComPtr<ID3DBlob>,ComPtr<ID3DBlob>> bytecode(ComPtr<ID3DBlob>* cs=nullptr,ComPtr<ID3DBlob>* resolve=nullptr,ComPtr<ID3DBlob>* final_ps=nullptr) {
        // Leave the CPU player usable on systems without the shader compiler.
        // Returned blobs keep their COM vtables in the compiler module.
        static HMODULE dll = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll)
            throw std::runtime_error("No system D3DCompiler 47");
        auto compile = reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(dll, "D3DCompile"));
        if (!compile)
            throw std::runtime_error("No D3DCompile");
        auto build = [&](const char* entry, const char* profile) {
            D3D_SHADER_MACRO defines[] = {{"HEXEN_LIVE", "1"},
                {profile[0]=='c'?"HEXEN_COMPUTE_PROXY":nullptr,"1"}, {nullptr, nullptr}};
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
        if (cs) *cs=build("csProxy","cs_5_0");
        if (final_ps) *final_ps=build("psFinal","ps_5_0");
        if (resolve) *resolve=build("csResolve","cs_5_0");
        return {v,p};
    }
    void compile_shaders() {
        auto [v,p]=bytecode();
        hr_check(device->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &vs),
                 "Hybrid VS");
        hr_check(device->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &ps),
                 "Hybrid PS");
    }
    LiveHybrid(ID3D11Device* dev, ID3D11DeviceContext* c, HybridStats& counters, bool check,
               Shaders* cache=nullptr, Dx12Hybrid* renderer=nullptr,
               int g1_w=320, int g1_h=192, int g2_w=384, int g2_h=224, DXGI_FORMAT out_fmt=format)
        : device(dev), ctx(c), stats(counters), verify(check) {
        dx=renderer;
        if (dx) {
            g1_w = int(dx->grid1_w); g1_h = int(dx->grid1_h);
            g2_w = int(dx->grid2_w); g2_h = int(dx->grid2_h);
            out_fmt = dx->fmt;
        }
        output_fmt = out_fmt;
        grid1_w = g1_w; grid1_h = g1_h;
        grid2_w = g2_w; grid2_h = g2_h;
        compact_w = std::max(grid1_w, grid2_w);
        compact_h = grid1_h + grid2_h;
        flow_w = (grid2_w + 15) / 16;
        flow_h = (grid2_h + 15) / 16;
        if (grid2_w <= 0 || grid2_h <= 0 || (grid2_w % 8) || (has_first() && (grid1_w <= 0 || grid1_h <= 0 || (grid1_w % 8))))
            throw std::runtime_error("Hybrid grid dimensions must be 8-aligned");
        if (dx) {
            if (has_first()) first.resize(size_t(grid1_w) * grid1_h * 3);
            second.resize(size_t(grid2_w) * grid2_h * 3);
            guide.data.resize(size_t(grid2_w) * grid2_h * 4);
            edit.data.resize(size_t(grid2_w) * grid2_h * 4);
            return;
        }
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
        hr_check(device->CreateBuffer(&b, nullptr, &grid_view), "Hybrid grid view");
        compact = texture(compact_w, compact_h, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        hr_check(device->CreateRenderTargetView(compact.Get(), nullptr, &compact_target),
                 "Hybrid proxy target");
        hr_check(device->CreateShaderResourceView(compact.Get(), nullptr, &compact_view), "Hybrid proxy SRV");
        flow = texture(flow_w, flow_h, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        hr_check(device->CreateRenderTargetView(flow.Get(),nullptr,&flow_target),"Hybrid motion target");
        hr_check(device->CreateShaderResourceView(flow.Get(),nullptr,&flow_view),"Hybrid motion view");
        init_grid(guide);
        init_grid(edit);
        for (auto& slot : ring) {
            slot.input = texture(compact_w, compact_h);
            D3D11_QUERY_DESC desc{D3D11_QUERY_EVENT, 0};
            hr_check(device->CreateQuery(&desc, &slot.event), "Hybrid readiness");
        }
        if (has_first()) first.resize(size_t(grid1_w) * grid1_h * 3);
        second.resize(size_t(grid2_w) * grid2_h * 3);
    }
    bool matches(int w, int h, int x, int y, int index, int model, uint64_t gen, float scale) const {
        const float eff_scale = is_hdr() ? scale : 1.f;
        return width == w && height == h && x == cx && y == cy && preset == index && family == model &&
               gen == generation && white == eff_scale;
    }
    void configure(int w, int h, int x, int y, int index, int model, uint64_t gen, float scale) {
        width = w;
        height = h;
        cx = x;
        cy = y;
        preset = index;
        family = model;
        generation = gen;
        white = is_hdr() ? scale : 1.f;
        last = uploaded = last_mask_stamp = 0;
        uploaded_image = {};
        offered = ready = awaiting_settle = false;
        if (dx) dx->invalidate_grids();
        cadence={}; predictor.clear();
        generated=nullptr;
        sampled_at=stable_since=uploaded_prediction=predicted_at=0;
        owned.Reset();
        owned_view.Reset();
        for (auto& slot : ring) {
            slot.stamp = 0;
            if (verify)
                slot.control = texture(w, h, 0, output_fmt);
        }
    }
    void draw(Target& target, int action, Alignment a, int split_mode = 0, int split_x = 0) {
        int w = action == 1 ? compact_w : width, h = action == 1 ? compact_h : height;
        if (action==2) { w=flow_w; h=flow_h; }
        const int hdr_flag = is_hdr() ? 1 : 0;
        const float hdr_white = is_hdr() ? white : 1.f;
        Settings s{width, height, w, h, action, hdr_flag, hdr_white, 1};
        Dx12Hybrid::GridView gv{grid1_w, grid1_h, grid2_w, grid2_h, split_x, split_mode, 0, 0};
        ctx->UpdateSubresource(params.Get(), 0, nullptr, &s, 0, 0);
        ctx->UpdateSubresource(alignment.Get(), 0, nullptr, &a, 0, 0);
        ctx->UpdateSubresource(grid_view.Get(), 0, nullptr, &gv, 0, 0);
        ID3D11Buffer* cb[] = {params.Get(), alignment.Get(), grid_view.Get()};
        ctx->PSSetConstantBuffers(0, 3, cb);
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
                owned = texture(width, height, D3D11_BIND_SHADER_RESOURCE, output_fmt);
                hr_check(device->CreateShaderResourceView(owned.Get(), nullptr, &owned_view),
                         "Hybrid source view");
            }
            ctx->CopySubresourceRegion(owned.Get(), 0, 0, 0, 0, input, 0, &box);
            source = owned_view;
            ++stats.copies;
        }
        bool cropped = dx || source.Get() == owned_view.Get();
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
        return poll(&a, b, pool, rate, work);
    }
    bool poll(universal_teacher::UniversalTeacherEngine* a, universal_teacher::UniversalTeacherEngine& b,
              returnal_fast::ThreadPool& pool, hexen::Rate rate=hexen::Rate::Full,double work=0) {
        Slot* found = nullptr;
        D3D11_MAPPED_SUBRESOURCE m{};
        if(dx) {
            // A switch may leave different fences in flight. A larger value
            // on the other timeline never authorizes a readback.
            const auto direct=dx->selection || !dx->compute ? dx->retired() : 0;
            const auto asyncDone=dx->compute ? dx->proxy_done->GetCompletedValue() : 0;
            if (asyncDone==UINT64_MAX) throw std::runtime_error("DX12 proxy device removed");
            for(int i=0;i<3;++i) {
                const auto& s=dx->ring[i];
                if(ring[i].stamp && s.proxy<=(s.async_proxy?asyncDone:direct) && (!found || ring[i].stamp>found->stamp))
                    found=ring+i;
            }
            if(!found) return false;
            if (dx->selection) {
                const auto& s=dx->ring[found-ring];
                dx->router.observe(s.generation,s.submitted,s.delta,
                                   Dx12QueueTrace::clock_ms()-s.submitted,*dx->selection);
            }
            m.pData=dx->ring[found-ring].mapped;
            m.RowPitch=dx->compact_pitch;
        } else {
        for (auto& slot : ring)
            if (slot.stamp) {
                auto hr = ctx->GetData(slot.event.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
                hr_check(hr, "Hybrid slot query");
                if (hr == S_OK && (!found || slot.stamp > found->stamp))
                    found = &slot;
            }
        if (!found)
            return false;
        auto hr = ctx->Map(found->input.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
            return false;
        hr_check(hr, "Hybrid proxy map");
        }
        // The packed proxy is RGBA16F, the QNN frontend expects interleaved
        // RGB float values. The first and second grid pitches need not match.
        bool same = ready;
        float change=0;
        if (ready && rate!=hexen::Rate::Full) {
            // Read only from the mapped texture. Never write combined memory.
            int n=0;
            for (int y=4;y<grid2_h;y+=9) {
                auto src=(const __fp16*)((const BYTE*)m.pData+(grid1_h+y)*m.RowPitch);
                for(int x=4+y%5;x<grid2_w;x+=11) {
                    auto old=second.data()+3*(grid2_w*y+x);
                    float diff=0;
                    for(int k=0;k<3;++k) diff+=std::abs(old[k]-float(src[x*4+k]));
                    change+=std::min(.5f,diff);
                    ++n;
                }
            }
            change/=std::max(1,n);
        }
        for (int y = 0; y < compact_h; ++y) {
            const bool is_p1 = has_first() && y < grid1_h;
            int w = is_p1 ? grid1_w : grid2_w;
            const auto* p = (const __fp16*)((const BYTE*)m.pData + y * m.RowPitch);
            auto* q = is_p1 ? first.data() + size_t(y) * grid1_w * 3 : second.data() + size_t(y - grid1_h) * grid2_w * 3;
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
        if(!dx) ctx->Unmap(found->input.Get(), 0);
        if (verify) {
            auto status = ctx->Map(found->control.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
            hr_check(status, "Hybrid control map");
            if (is_hdr()) {
                if (has_first() && a)
                    a->downsample_proxy_pair_rgba16f((const BYTE*)m.pData, m.RowPitch, check1, b, check2, 1.f / white, pool);
                else
                    b.downsample_proxy_rgba16f((const BYTE*)m.pData, m.RowPitch, check2, 1.f / white, pool);
            } else {
                if (has_first() && a)
                    a->downsample_proxy_pair((const BYTE*)m.pData, m.RowPitch, check1, b, check2, pool);
                else
                    b.downsample_proxy((const BYTE*)m.pData, m.RowPitch, check2, pool);
            }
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
            if (has_first()) compare(first, check1);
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
    void passthrough(IDXGISwapChain1* chain, ID3D12Resource* borrowed) {
        if (!dx || !borrowed || dx->work==Dx12Hybrid::Work::Full)
            throw std::runtime_error("Missing direct passthrough source");
        dx->render(chain,Settings{width,height,width,height,0,is_hdr()?1:0,is_hdr()?white:1.f,1},Alignment{},
                   false,false,nullptr,nullptr,false,borrowed);
        if (dx->work==Dx12Hybrid::Work::Blit) ++stats.blits;
        else if (dx->work==Dx12Hybrid::Work::Draw) ++stats.plain_draws;
        else { ++stats.proxy_only; ++stats.submitted; }
        ++stats.unedited;
        ++stats.dx12_frames;
        ++stats.frames;
    }
    template <class Match>
    void finish(ID3D11Texture2D* back, const universal_teacher::PublishedEffect* effect, Match& match,
                float strength, int lock, bool regions, bool hud, double now, double period,
                double work=0, bool local_motion=false, Target target={},IDXGISwapChain1* chain=nullptr,
                overlay_extras::ImageTuning image={}, int split_mode=0, int split_x=0) {
        if (!dx && !target)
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
            const int gw = grid2_w, gh = grid2_h;
            auto row = [&](int y, bool colors) {
                auto p = colors ? effect->proxy.data() : (generated ? generated->data() : effect->edit.data());
                return match.motion ? match.motion->row(p, y, gw * 3, colors) : p + size_t(y) * gw * 3;
            };
            if (regions) {
                if (!guard.build([&](int y) { return row(y, true); }, second.data(), gw, gh, match.dx,
                                 match.dy)) {
                    match.accept = false;
                    ++stats.blocked;
                }
                stats.masked += guard.cleared;
            }
            if (match.accept && ((regions && last_mask_stamp != stable_since) || match.motion || was_local ||
                                 uploaded_prediction!=predicted_at || uploaded != effect->capture_ms ||
                                 !(uploaded_image == image))) {
                const bool tuned = image.active();
                if (tuned) tune_scratch.resize(size_t(gw) * 4 + 32);
                const float* base_edit = generated ? generated->data() : effect->edit.data();
                for (int y = 0; y < gh; ++y) {
                    const float* g = row(y, true);
                    const float* e = nullptr;
                    if (tuned) {
                        universal_teacher::UniversalTeacherEngine::tune_edit_row(
                            base_edit, g, match.motion, gw, gh, y, image, tune_scratch.data());
                        e = tune_scratch.data();
                    } else {
                        e = row(y, false);
                    }
                    for (int x = 0; x < gw; x += 4) {
                        int pos = y * gw + x;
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
                if(!dx) ctx->UpdateSubresource(edit.texture.Get(), 0, nullptr, edit.data.data(), gw * 8, 0);
                if(!dx) ctx->UpdateSubresource(guide.texture.Get(), 0, nullptr, guide.data.data(), gw * 8, 0);
                uploaded_prediction=predicted_at;
                uploaded = effect->capture_ms;
                uploaded_image = image;
                was_local = match.motion != nullptr;
                last_mask_stamp = stable_since;
                if (!++grid_version) ++grid_version;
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
        const bool refine=match.accept && regions && local_motion && sampled_at>last;
        if(refine) ++stats.refinements;
        if(dx) {
            int slot=dx->pending;
            dx->render(chain,Settings{width,height,width,height,0,is_hdr()?1:0,is_hdr()?white:1.f,1},
                       pose,match.accept,refine,edit.data.data(),guide.data.data(),false,nullptr,
                       grid_version,split_x,split_mode);
            // Event is a hint only. poll() rechecks the completed fence.
            if(wake && wake_queue && FAILED(dx->proxy_fence(slot)->SetEventOnCompletion(dx->ring[slot].proxy,wake)))
                wake_queue.Reset();
            ring[slot].stamp=sampled_at;
            ring[slot].lead=dx_lead;
            ++stats.submitted;
            ++stats.dx12_frames;
        } else {
            if(refine){draw(flow_target,2,pose);pose.regional|=4;}
            draw(target,match.accept ? 7 : 0,pose,split_mode,split_x);
        }
        generated=nullptr;
        predicted_at=0;
        source.Reset();
        ++stats.frames;
    }
};
