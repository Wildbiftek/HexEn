// Isolated host costs. These workloads share data, so their timings are not additive.
#include "neural_history.hpp"
#include <cstdio>

template<class Fn> double median_ms(Fn fn) {
    std::array<double,101> times;
    for(int i=-15;i<101;++i) {
        const auto t=neural::clock_ms();
        fn();
        if(i>=0) times[i]=neural::clock_ms()-t;
    }
    std::sort(times.begin(),times.end());
    return times[50];
}

int main() {
    neural::Pool pool(8);
    std::puts("width,height,sync_ms,copy_ms,confidence_ms,mix_ms,linear_ms,cubic_ms");
    for(const auto size:{std::pair{320,192},std::pair{384,224},std::pair{512,288}}) {
        const int w=size.first,h=size.second,n=w*h;
        neural::Pass p;
        p.right=p.w=w;
        p.bottom=p.h=h;
        p.cfg.variant=4;
        p.neural.resize(3*n);
        p.warped.resize(3*n);
        p.lanes.resize(3*n);
        p.source.resize(3*n);
        p.confidence.resize(n);
        std::vector<float> cur(n*3);
        for(int i=0;i<3*n;++i) {
            cur[i]=float(i%97)/97;
            p.source[i]=cur[i]+float(i%7)/255;
            p.neural[i]=cur[i]*.95f;
        }
        auto run=[&](auto fn){
            return median_ms([&]{pool.parallel_for([&](int b,int count) {
                fn(w*(b*h/count),w*((b+1)*h/count));
            });});
        };
        auto sync=run([](int,int){std::atomic_signal_fence(std::memory_order_seq_cst);});
        auto copy=run([&](int i,int end){
            std::memcpy(p.warped.data()+3*i,cur.data()+3*i,(end-i)*3*sizeof(float));
        });
        auto conf=run([&](int i,int end){
            for(;i<end;i+=4) {
                const auto a=vld3q_f32(cur.data()+3*i),b=vld3q_f32(p.source.data()+3*i);
                auto diff=vmaxq_f32(vabdq_f32(a.val[0],b.val[0]),vmaxq_f32(
                    vabdq_f32(a.val[1],b.val[1]),vabdq_f32(a.val[2],b.val[2])));
                vst1q_f32(p.confidence.data()+i,vmaxq_f32(vdupq_n_f32(0),
                    vsubq_f32(vdupq_n_f32(1),vdivq_f32(diff,vdupq_n_f32(.055f)))));
            }
        });
        auto mix=run([&](int i,int end){
            for(;i<end;i+=4) p.integer4(i,i,cur.data(),cur.data(),1,.055f,1);
        });
        auto sample=[&](int sampler) {
            p.cfg.sampler=sampler;
            return run([&](int i,int end){
                for(;i<end;++i) for(int c=0;c<3;++c)
                    p.warped[i*3+c]=p.sample(i%w+.25f,i/w+.5f,c);
            });
        };
        const auto linear=sample(0),cubic=sample(1);
        std::printf("%d,%d,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f\n",w,h,sync,copy,conf,mix,linear,cubic);
    }
}
