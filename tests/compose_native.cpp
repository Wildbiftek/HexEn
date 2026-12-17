// Pixel parity against the independent scalar corner expansion, no weights.
#include <array>
#include <cassert>
#include <cstdio>
#include <random>
#include <utility>
#include "universal_teacher_engine.hpp"

using Engine = universal_teacher::UniversalTeacherEngine;
using Clock = std::chrono::steady_clock;

static void run(int w,int h,int gw,int gh,bool mapped,bool bench,returnal_fast::ThreadPool& pool) {
    Engine engine(Engine::CompositorCanvasTag{},gw,gh);
    foveated::Layout mapping;
    if(mapped) {
        foveated::Settings settings;
        settings.width=45;
        settings.x=15;
        assert(mapping.build(w,h,512,288,gw,gh,settings,false,true));
        engine.configure_layout(w,h,&mapping);
    } else engine.configure(w,h);
    const int pitch=w*4+16;
    std::vector<uint8_t> src(h*pitch),fast(src.size(),73),control(fast);
    std::vector<float> edit(gw*gh*3),proxy(edit.size());
    std::mt19937 rng(1009);
    for(auto& p:src) p=uint8_t(rng());
    for(auto& p:proxy) p=(rng()%65536)/65535.f;
    for(auto& p:edit) p=(int(rng()%65536)-32768)/131072.f;
    auto compose=[&](bool optimized,int shift,int split) {
        engine.set_fast_host_pipeline(optimized);
        engine.compose_edit(edit,proxy,src.data(),pitch,(optimized?fast:control).data(),pitch,
                            .81f,1.35f,true,shift,shift/2,pool,split);
    };
    for(int dx:{-17,0,13}) for(int split:{0,w/3}) {
        compose(false,dx,split);
        compose(true,dx,split);
        assert(fast==control);
    }
    if(!bench) return;
    std::vector<double> samples;
    for(int i=-20;i<160;i++) {
        auto start=Clock::now();
        compose(true,0,0);
        if(i>=0) samples.push_back(std::chrono::duration<double,std::milli>(Clock::now()-start).count());
    }
    std::sort(samples.begin(),samples.end());
    std::printf("%d %d %d %.5f %.5f\n",w,gw,int(mapped),samples[79],samples[151]);
}
int main(int argc,char** argv) {
    const bool bench=argc==2 && std::string(argv[1])=="--bench";
    returnal_fast::ThreadPool pool(bench?8:2);
    if(!bench) {
        for(int width:{161,251,384,527,735,1365}) run(width,193,384,224,false,false,pool);
        run(1137,640,320,192,true,false,pool);
        run(2880,1800,512,288,false,false,pool);
        return 0;
    }
    for(auto g:{std::pair{384,224},std::pair{512,288},std::pair{640,360}})
        run(2880,1800,g.first,g.second,false,true,pool);
    run(2880,1800,320,192,true,true,pool);
    run(1280,720,640,360,false,true,pool);
}
