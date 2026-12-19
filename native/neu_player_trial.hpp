#pragma once
// Linked only by the benchmark executable. No DLL resolution or model
// imports in HexEn itself. This invocation borrows one synchronous session.
namespace hexen::midpoint {
using TrialInvoke=double(*)(void*,const char*,void**,const size_t*,size_t);
extern "C" __declspec(dllimport) int flow_trial(const wchar_t*,int(*)(void*,TrialInvoke));
extern "C" __declspec(dllimport) void* neu_open(const wchar_t*,void*,TrialInvoke,int,int);
extern "C" __declspec(dllimport) void neu_close(void*);
extern "C" __declspec(dllimport) double neu_pair(void*,const uint8_t*,const uint8_t*,int,int,float*,double*);

struct NeuTrial {
    void* net=nullptr;
    std::vector<float> field=std::vector<float>(384*256*5);
    uint64_t calls=0;
    std::atomic<uint64_t> accepted{0};
    double host_ms=0,htp_ms=0,corr_ms=0;
    ~NeuTrial() { if(net) neu_close(net); }

    void infer(const Buffer& a,const Buffer& b,int w,int h) {
        double corr=0;
        double start=motion::stamp();
        auto ms=neu_pair(net,reinterpret_cast<const uint8_t*>(a.data()),
                         reinterpret_cast<const uint8_t*>(b.data()),w,h,field.data(),&corr);
        host_ms+=motion::stamp()-start;
        if(!(ms>0)) throw std::runtime_error("Failed NeuFlow inference");
        ++calls; htp_ms+=ms; corr_ms+=corr;
    }
    Shift propose(const Buffer& a,const Buffer& b,int w,int h,int x,int y) {
        if(x+tile<=w && y+tile<=h) {
            int i=(y+tile/2)*240/h*384+(x+tile/2)*384/w;
            const auto p=field.data()+5*i;
            float dx=p[2]*(w-1)/383.f,dy=p[3]*(h-1)/239.f;
            if(std::abs(dx)<w*.25f && std::abs(dy)<h*.25f) {
                Shift v;
                split_quarter(int(std::round(dx*4)),v.x,v.fx,v.quarter_x);
                split_quarter(int(std::round(dy*4)),v.y,v.fy,v.quarter_y);
                v.filtered=true;
                if(follows_pan(a,b,w,h,x,y,v)) {
                    accepted.fetch_add(1,std::memory_order_relaxed);
                    return v;
                }
            }
        }
        return search(a.data(),b.data(),w,h,x,y);
    }
};
inline thread_local NeuTrial* trial=nullptr;
inline thread_local std::function<int(void*,TrialInvoke)> session;
template<class Run>
int with_neu(const wchar_t* dir,Run run) {
    session=[&](void* ctx,TrialInvoke invoke) {
        NeuTrial engine;
        engine.net=neu_open(dir,ctx,invoke,2,8);
        if(!engine.net) return 1;
        trial=&engine;
        try {
            int code=run(engine);
            trial=nullptr;
            return code;
        } catch(...) {
            trial=nullptr;
            return 1;
        }
    };
    int code=flow_trial(dir,[](void* ctx,TrialInvoke invoke)->int {
        try {return session(ctx,invoke);} catch(...) {return 1;}
    });
    session={};
    return code;
}
} // namespace hexen::midpoint
