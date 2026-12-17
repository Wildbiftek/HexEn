#pragma once
// Producer-private experimental recurrence. Never read a displayed or styled pixel.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <mutex>
#include <vector>
#include <utility>
#include "local_motion.hpp"
#include "pan_recovery.hpp"

namespace neural {
using Pool = returnal_fast::ThreadPool;
inline double clock_ms() {
    return std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
struct Config {
    int variant=0, motion=-1, sampler=-1, source=0, precision=0;
    float strength=.5f, threshold=.055f, max_age=100;
    bool fb=false, lab=false, hold=true;
    int fault=0, fault_frame=-1;
    float perturb=.04f;
    void validate() const {
        if(variant<0 || variant>6 || motion< -1 || motion>2 || sampler< -1 || sampler>1 ||
           source<0 || source>2 || precision<0 || precision>2 || !(strength>=0 && strength<=1) ||
           !(threshold>=.001f && threshold<=.25f) || !(max_age>=1 && max_age<=500) ||
           !(perturb>=0 && perturb<=1) || fault<0 || fault>5 || (fault && !lab))
            throw std::invalid_argument("Invalid neural history settings");
    }
    int estimator() const { return motion>=0 ? motion : variant==1?0:variant==2?1:2; }
    bool cubic() const { return sampler<0 ? variant==5 : sampler==1; }
};
// Initial CLI configuration is immutable once worker threads start. The UI
// publishes a whole mode/strength/reset event in one atomic transaction.
inline Config startup[2];
inline std::atomic<uint64_t> command[2]{};
inline uint64_t change(int family,int mode,int percent) {
    auto& event=command[family];
    const auto value=((event.load()>>16)+1)<<16 | (uint64_t(percent)<<8) | unsigned(mode);
    event.store(value);
    return value;
}
inline Config settings(int family,uint64_t event) {
    Config c=startup[family];
    if(event) {
        c.variant=int(event&255);
        c.strength=float((event>>8)&255)*.01f;
    }
    return c;
}
inline float half_store(float x,int precision) {
    x=std::clamp(x,0.f,1.f);
    if(precision==2) return x;
    __fp16 h=__fp16(x);
    if(!precision && float(h)>x) {
        uint16_t bits;
        std::memcpy(&bits,&h,2);
        --bits;
        std::memcpy(&h,&bits,2);
    }
    return float(h);
}
struct Flow { float x=0,y=0,trust=0; };
struct Times {
    double motion=0, sample=0, publication=0, lift=0;
};
// The panel receives a small copy, never a pointer into a worker's scratch.
struct Monitor {
    std::atomic<int64_t> watch_until{0};
    std::mutex lock;
    double updated=0;
    uint64_t event=0;
    std::vector<float> samples;
    void submit(const std::vector<float>& data,int w,int h,uint64_t generation) {
        if(!watch_until.load(std::memory_order_relaxed)) return;
        const double now=clock_ms();
        if(now>watch_until.load(std::memory_order_relaxed)) return;
        std::lock_guard<std::mutex> guard(lock);
        if(now-updated<100 && generation==event) return;
        updated=now;
        event=generation;
        samples.resize(48*24);
        for(int y=0;y<24;++y) for(int x=0;x<48;++x)
            samples[y*48+x]=data[((2*y+1)*h/48)*w+(2*x+1)*w/96];
    }
    std::vector<float> read(uint64_t generation) {
        const double now=clock_ms();
        watch_until.store(int64_t(now)+800);
        std::lock_guard<std::mutex> guard(lock);
        if(generation!=event || now-updated>1000) return {};
        return samples;
    }
};
inline Monitor monitors[2];

struct Pass {
    int monitor=-1;
    uint64_t generation=0;
    Config cfg;
    int w=0,h=0,cols=0,gx=0,gy=0;
    int left=0,top=0,right=0,bottom=0;
    uint64_t id=0, next=0, prior=0;
    double stamp=0, time=0, age=0;
    bool active=false, frozen=false, aligned=false;
    float scale=0;
    Times cost;
    std::vector<float> source, neural, warped, confidence, lanes;
    std::vector<Flow> field;
    void reset() { id=prior=0; stamp=0; active=frozen=aligned=false; }
    const float* history() const { return active?lanes.data():nullptr; }
    void begin(Config config,uint64_t frame,double at,float blend) {
        cfg=config; next=frame; time=at; scale=blend; cost={}; prior=id;
    }

    // Bilinear on the valid rectangle. Never draw from reflected network padding.
    float linear(const std::vector<float>& a,float x,float y,int c) const {
        x=std::clamp(x,float(left),float(right-1));
        y=std::clamp(y,float(top),float(bottom-1));
        const int ix=int(x),iy=int(y),dx=ix+1<right?3:0,dy=iy+1<bottom?3*w:0;
        const auto* p=a.data()+3*(iy*w+ix)+c;
        const float fx=x-ix,fy=y-iy;
        const float u=p[0]+(p[dx]-p[0])*fx;
        const float v=p[dy]+(p[dy+dx]-p[dy])*fx;
        return u+(v-u)*fy;
    }
    struct Axis {
        float low,mid,high,center;
        explicit Axis(float f) {
            low=-.5f*f*(1-f)*(1-f);
            high=-.5f*f*f*(1-f);
            mid=1-low-high;
            center=(.5f*f+2*f*f-1.5f*f*f*f)/mid;
        }
    };
    float sample(float x,float y,int c) const {
        const int ix=int(x),iy=int(y);
        if(x==ix && y==iy) return neural[(iy*w+ix)*3+c];
        if(!cfg.cubic()) return linear(neural,x,y,c);
        Axis a(x-ix),b(y-iy);
        const float u=ix+a.center,v=iy+b.center;
        const float center=a.mid*b.mid, l=a.low*b.mid,r=a.high*b.mid,
                    up=b.low*a.mid,down=b.high*a.mid;
        return (center*linear(neural,u,v,c)+l*linear(neural,ix-1,v,c)+
                r*linear(neural,ix+2,v,c)+up*linear(neural,u,iy-1,c)+
                down*linear(neural,u,iy+2,c))/(center+l+r+up+down);
    }
    // The same tile search as display compensation, but on two *source*
    // frames belonging to this pass. The display field may be several frames newer.
    Flow tile(const float* cur,int x,int y) const {
        Flow f{float(-gx),float(-gy),1};
        const int px=x-gx,py=y-gy,stride=w*3;
        if(x<left || y<top || x+16>right || y+16>bottom) return {};
        const auto* now=cur+3*(y*w+x);
        if(cfg.estimator()==2 && px>=left+9 && py>=top+9 && px+25<=right && py+25<=bottom) {
            float rx=0,ry=0;
            const auto* old=source.data()+3*(py*w+px);
            if(universal_teacher::LocalMotion::match_residual(old,now,stride,gx,gy,rx,ry)) {
                if(std::abs(rx)+std::abs(ry)>12) return {};
                f.x+=rx; f.y+=ry;
                if(cfg.fb || cfg.variant==6) {
                    if(x<left+9 || y<top+9 || x+25>right || y+25>bottom) return {};
                    const auto* rev=old+3*(int(std::round(ry))*w+int(std::round(rx)));
                    float sx=0,sy=0;
                    // Check the source correspondence in the reverse direction.
                    int bx=int(std::round(rx)),by=int(std::round(ry));
                    if(x+bx<left+9 || y+by<top+9 || x+bx+25>right || y+by+25>bottom ||
                       !universal_teacher::LocalMotion::match_residual(now+3*(by*w+bx),rev,stride,-gx,-gy,sx,sy)
                       || std::abs(sx+rx)+std::abs(sy+ry)>1.5f) return {};
                }
            }
        }
        // Reject flat tiles, repeated patterns and poor global fallbacks.
        float lo=1,hi=0,error=0,alt=0;
        const int ax=int(std::round(f.x)),ay=int(std::round(f.y));
        if(x+ax<left || x+ax+16>right || y+ay<top || y+ay+16>bottom) return {};
        for(int j=2;j<16;j+=4) for(int i=2;i<16;i+=4) {
            const int pos=(j*w+i)*3;
            const auto* a=now+pos;
            const auto* b=source.data()+3*((y+j+ay)*w+x+i+ax);
            float l=.25f*(a[0]+2*a[1]+a[2]);
            lo=std::min(lo,l); hi=std::max(hi,l);
            for(int c=0;c<3;++c) {
                error+=std::abs(a[c]-b[c]);
                alt+=std::abs(a[c]-b[(i<8?12:-12)+c]);
            }
        }
        if(hi-lo<.019f || error>48*cfg.threshold || ((ax||ay) && alt<=error+.06f)) return {};
        if(cfg.variant>=4) f.trust=std::min(1.f,(hi-lo)*12);
        return f;
    }
    // When a narrow pan is visible in the background but the moving
    // foreground dominates full-frame SAD, score the inlier population.
    bool verify_global(const float* current) {
        auto cost=[&](int dx,int dy) {
            float error=0;
            int n=0;
            for(int y=top+5;y<bottom-5;y+=9) for(int x=left+5;x<right-5;x+=9) {
                if(x-dx<left || x-dx>=right || y-dy<top || y-dy>=bottom) continue;
                const auto* a=current+3*(y*w+x);
                const auto* b=source.data()+3*((y-dy)*w+x-dx);
                const float d=std::max({std::abs(a[0]-b[0]),std::abs(a[1]-b[1]),std::abs(a[2]-b[2])});
                error+=std::min(.1f,d);
                ++n;
            }
            return n?error/n:1.f;
        };
        float best=cost(gx,gy);
        if(cfg.estimator() && !gx && !gy && best>.009f) {
            const float initial=best;
            for(int r=1;r<=4;++r) for(auto d:{-r,r}) {
                for(auto o:{std::pair{d,0},std::pair{0,d}}) {
                    const float score=cost(o.first,o.second);
                    if(score<best && score<initial*.72f) {best=score;gx=o.first;gy=o.second;}
                }
            }
        }
        return best<.069f;
    }

    // Integer motion is common on aligned grids. Evaluate four RGB tests
    // together, preserving full current precision on every rejected lane.
    void integer4(int i,int j,const float* cur,const float* in,
                  float trust,float limit,float fade) {
        const auto a=vld3q_f32(cur+3*i), b=vld3q_f32(source.data()+3*j);
        auto residual=[&](const float32x4x3_t& p) {
            return vmaxq_f32(vabdq_f32(a.val[0],p.val[0]),
                vmaxq_f32(vabdq_f32(a.val[1],p.val[1]),vabdq_f32(a.val[2],p.val[2])));
        };
        const auto err=residual(b);
        auto ok=vcltq_f32(err,vdupq_n_f32(limit));
        if(gx || gy) {
            const auto still=residual(vld3q_f32(source.data()+3*i));
            ok=vbicq_u32(ok,vandq_u32(vcltq_f32(still,vdupq_n_f32(.003f)),
                                     vcgtq_f32(err,vaddq_f32(still,vdupq_n_f32(.001f)))));
        }
        auto conf=vdupq_n_f32(trust*fade);
        if(cfg.variant>=4) conf=vmulq_f32(conf,vsubq_f32(vdupq_n_f32(1),vdivq_f32(err,vdupq_n_f32(limit))));
        if(cfg.variant==6) conf=vmulq_f32(conf,conf);
        conf=vbslq_f32(ok,conf,vdupq_n_f32(0));
        vst1q_f32(confidence.data()+i,conf);
        const auto blend=vmulq_n_f32(conf,cfg.strength);
        const auto valid=vcgtq_f32(conf,vdupq_n_f32(0));
        auto base=vld3q_f32(in+3*i), prev=vld3q_f32(neural.data()+3*j);
        float32x4x3_t mixed{};
        for(int c=0;c<3;++c) {
            const auto v=base.val[c];
            const auto m=vaddq_f32(v,vmulq_f32(blend,vsubq_f32(prev.val[c],v)));
            mixed.val[c]=vbslq_f32(valid,vcvt_f32_f16(vcvt_f16_f32(m)),v);
        }
        vst3q_f32(lanes.data()+3*i,mixed);
        vst3q_f32(warped.data()+3*i,prev);
    }

    template<class Engine>
    const float* prepare(const Engine& e,const std::vector<float>& cur,const std::vector<float>& input,Pool& pool) {
        const int width=e.grid_w(),height=e.grid_h();
        age=time-stamp;
        const bool compatible=id && w==width && h==height && left==e.off_x() && top==e.off_y() &&
            right==left+e.fit_w() && bottom==top+e.fit_h() && next>id && age>0 && age<=cfg.max_age;
        w=width; h=height; cols=(w+15)/16;
        left=e.off_x(); top=e.off_y(); right=left+e.fit_w(); bottom=top+e.fit_h();
        const size_t n=size_t(w)*h;
        if(cur.size()!=3*n || input.size()!=3*n) throw std::runtime_error("History geometry mismatch");
        auto t=clock_ms();
        const bool same=compatible && std::memcmp(source.data(),cur.data(),3*n*sizeof(float))==0;
        // An identical source must not iterate the network on its own output.
        // For two passes, both compare the unmodified source, never the bridge.
        frozen=cfg.hold && same;
        if(frozen) return history();
        active=false; aligned=false; gx=gy=0;
        confidence.assign(n,0.f);
        field.assign(cols*((h+15)/16),{});
        if(!compatible || cfg.strength==0) return nullptr;
        if(!same && cfg.estimator()!=0) {
            if(!e.align_display(source,cur,gx,gy,true,pan::Mode::Scaled) ||
               std::abs(gx)>w/14 || std::abs(gy)>h/10) return nullptr;
        }
        if(!same && !verify_global(cur.data())) return nullptr;
        const int rows=(h+15)/16;
        pool.parallel_for([&](int band,int bands){
            for(int y=band;y<rows;y+=bands)
                for(int x=0;x<cols;++x) field[y*cols+x]=tile(cur.data(),x*16,y*16);
        });
        cost.motion=clock_ms()-t;
        t=clock_ms();
        warped.resize(n*3); lanes.resize(n*3);
        float limit=cfg.threshold*(cfg.variant==1?.35f:1.f);
        const float fade=cfg.variant>=4?std::clamp(2.f-2.f*float(age)/cfg.max_age,0.f,1.f):1.f;
        const int fault=(cfg.fault_frame<0 || next==uint64_t(cfg.fault_frame))?cfg.fault:0;
        pool.parallel_for([&](int band,int bands){
            for(int y=band*h/bands;y<(band+1)*h/bands;++y) {
                for(int x=0;x<w;++x) {
                    int i=y*w+x,k=3*i;
                    const Flow f=field[(y/16)*cols+x/16];
                    const float sx=x+f.x,sy=y+f.y;
                    auto reject=[&] {
                        for(int c=0;c<3;++c) lanes[k+c]=warped[k+c]=input[k+c];
                    };
                    if(!f.trust || sx<left || sy<top || sx>right-1 || sy>bottom-1) {reject();continue;}
                    float error=0,still=0;
                    const bool integer=sx==int(sx) && sy==int(sy);
                    int j=3*(int(sy)*w+int(sx));
                    if(!fault && integer && (x&15)<=12 && x+3<right && sx+3<right) {
                        integer4(i,j/3,cur.data(),input.data(),f.trust,limit,fade);
                        x+=3;
                        continue;
                    }
                    for(int c=0;c<3;++c) {
                        float old=integer?source[j+c]:linear(source,sx,sy,c);
                        error=std::max(error,std::abs(cur[k+c]-old));
                        still=std::max(still,std::abs(cur[k+c]-source[k+c]));
                    }
                    if(error>=limit || ((gx||gy) && still<.003f && error>still+.001f)) {reject();continue;}
                    float conf=f.trust*fade*(cfg.variant>=4?1.f-error/limit:1.f);
                    if(cfg.variant==6) conf*=conf;
                    confidence[i]=conf;
                    for(int c=0;c<3;++c) {
                        const float base=input[k+c];
                        float v=integer?neural[j+c]:sample(sx,sy,c);
                        if(fault==1) v=base+cfg.perturb;
                        if(fault==2) v=base+(c==0?cfg.perturb:c==2?-cfg.perturb:0);
                        if(fault==3) v=linear(neural,sx+7,sy-4,c);
                        if(fault==4) v=1-v;
                        if(fault==5) v=base+((i*197+c*31)%53<27?cfg.perturb:-cfg.perturb);
                        warped[k+c]=std::clamp(v,0.f,1.f);
                        float value=base+(cfg.strength*conf)*(warped[k+c]-base);
                        lanes[k+c]=conf>0?float(__fp16(value)):base;
                    }
                }
            }
        });
        cost.sample=clock_ms()-t;
        aligned=true;
        active=true;
        return history();
    }
    template<class Engine>
    void publish(const Engine& e,const std::vector<float>& cur,const std::vector<float>& input,
                 const uint16_t* head,Pool& pool) {
        if(monitor>=0) monitors[monitor].submit(confidence,w,h,generation);
        if(frozen) { id=next; stamp=time; return; }
        if(id && (next<=id || time<=stamp)) { reset(); return; }
        const double start=clock_ms();
        source.resize(cur.size()); neural.resize(cur.size());
        const float unit=e.out_scale(),zero=float(e.out_zp());
        pool.parallel_for([&](int band,int bands){
            for(int y=h*band/bands;y<h*(band+1)/bands;++y) {
                std::memcpy(source.data()+y*w*3,cur.data()+y*w*3,w*3*sizeof(float));
                for(int x=0;x<w;++x) {
                    const int i=y*w+x,k=i*3;
                    const auto* p=head+4*(y*e.field_w()+x);
                    float a=0;
                    if(active && confidence[i]>0 && !cfg.source)
                        a=scale*confidence[i]/(1.f+std::exp((zero-p[3])*unit));
                    for(int c=0;c<3;++c) {
                        const float raw=std::clamp(input[k+c]+(float(p[c])-zero)*(.25f*unit),0.f,1.f);
                        float v=a>0?raw+a*(warped[k+c]-raw):raw;
                        neural[k+c]=cfg.source==1?cur[k+c]:half_store(v,cfg.precision);
                    }
                }
            }
        });
        stamp=time; id=next;
        cost.publication=clock_ms()-start;
    }
};

struct Sequence {
    Pass pass[2];
    Config experiment;
    bool replay=false, enabled=false;
    int last=-1;
    uint64_t epoch=0, serial=0, frame=0;
    double at=0;
    bool async=false;
    void reset() { pass[0].reset();pass[1].reset();last=-1; }
    bool begin(bool a,int preset,bool worker,uint64_t seq,double ms,bool supported,bool pair=false) {
        const int family=a?0:1;
        const auto event=command[family].load();
        Config c=replay?experiment:settings(family,event);
        if(!supported || c.variant==0 || !c.strength) {
            if(enabled) reset();
            return enabled=false;
        }
        if(epoch!=event || worker!=async || last!=preset || !enabled) reset();
        epoch=event; async=worker; last=preset; enabled=true;
        if(!worker && !replay) { seq=++serial; if(ms<=0) ms=clock_ms(); }
        if(worker && (seq==0 || ms<=0)) { reset(); return enabled=false; }
        for(auto& p:pass) {
            p.begin(c,seq,ms,a?.73974609375f:.76708984375f);
            p.monitor=-1;
            p.generation=event;
        }
        if(!replay) pass[pair?1:0].monitor=family;
        return true;
    }
};
} // namespace neural
