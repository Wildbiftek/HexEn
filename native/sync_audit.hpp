#pragma once
// Lab only. The original client rectangle and its actual pre-Present backbuffer
// share a readback fence. Retain aggregate errors only. Never time these runs.
inline Json check_matched_sync(AnyStudentEngine& engine, const LiveHybrid& gpu,
                               Dx12Hybrid& dx, uint64_t id, int preset,
                               const hexen_hdr::HdrSurfaceParams& hdr, returnal_fast::ThreadPool& pool,
                               float strength, float boost,const overlay_extras::OverlayPostView* view) {
    const auto& a=dx.audit;
    if(!a.data || a.input) throw std::runtime_error("Missing matched audit");
    const int w=int(dx.width),h=int(dx.height);
    const auto& pair=engine.working(preset);
    auto& first=*engine.unified_engines.at(size_t(pair.pass1_idx));
    auto& last=*engine.unified_engines.at(size_t(pair.is_2x?pair.pass2_idx:pair.pass1_idx));
    std::vector<float> proxy;
    struct Error {
        uint64_t n=0,different=0;
        double sum=0,squared=0,peak=0;
        void add(double x,double y) {
            const double d=std::abs(x-y);
            if(!std::isfinite(d)) throw std::runtime_error("Nonfinite Sync audit sample");
            ++n;
            different+=d!=0;
            sum+=d;
            squared+=d*d;
            peak=std::max(peak,d);
        }
        Json report() const {
            if(!n) throw std::runtime_error("Empty Sync audit");
            return {{"channels",n},{"changed",different},{"mae",sum/n},
                    {"rms",std::sqrt(squared/n)},{"max",peak}};
        }
    } input,draw,total,effect;
    auto inspect=[&](auto& e,const auto& grid) {
        e.downsample_proxy_rgba16f(a.data,a.pitch,proxy,hdr.inv_white_scale,pool);
        if(grid.size()!=proxy.size()) throw std::runtime_error("Wrong Sync audit dimensions");
        for(size_t i=0;i<grid.size();++i) input.add(proxy[i],grid[i]);
    };
    if(gpu.has_first()) inspect(first,gpu.first);
    inspect(last,gpu.second);
    std::vector<uint8_t> cpu(size_t(h)*a.pitch);
    auto compare=[&](Error& err) {
        for(int y=0;y<h;++y) {
            auto src=reinterpret_cast<const __fp16*>(a.data+size_t(y)*a.pitch);
            auto dst=reinterpret_cast<const __fp16*>(a.data+size_t(h+y)*a.pitch);
            auto ref=reinterpret_cast<const __fp16*>(cpu.data()+size_t(y)*a.pitch);
            for(int x=0;x<w;++x) for(int c=0;c<3;++c) {
                int k=4*x+c;
                err.add(dst[k],ref[k]);
                if(&err==&total) effect.add(src[k],ref[k]);
            }
        }
    };
    double pm=0,qm=0,dm=0,cm=0;
    engine.compose_unified_sync(pair.is_2x?pair.pass2_idx:pair.pass1_idx,a.data,a.pitch,
        cpu.data(),a.pitch,strength,boost,true,pool,cm,0,view,&hdr);
    compare(draw);
    // A second inference with CPU downsampling is deliberately isolated from
    // benchmark runs. Zero temporal feedback avoids blending the two passes.
    engine.last_sync_input={};
    std::atomic<uint64_t> calls{0};
    int idx=engine.run_unified_infer_sync(preset,a.data,w,h,a.pitch,0,pool,pm,qm,dm,calls,
                                         nullptr,nullptr,nullptr,nullptr,false,true,nullptr,&hdr);
    engine.compose_unified_sync(idx,a.data,a.pitch,cpu.data(),a.pitch,strength,boost,true,pool,cm,0,view,&hdr);
    compare(total);
    if(calls.load()!=(pair.is_2x?2u:1u)) throw std::runtime_error("Incomplete CPU reference");
    return {{"id",id},{"proxy",input.report()},{"draw",draw.report()},
            {"end_to_end",total.report()},{"cpu_effect",effect.report()},{"extra_calls",calls.load()}};
}
