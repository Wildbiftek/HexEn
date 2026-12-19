#pragma once
// Research DLL only. Fixed 384 x 256 NeuFlow v2 with 240 valid rows.
// The device owns the graph buffers. All work is synchronous on the caller's
// thread except for bounded parallel CPU bands within a stage.
#include <fstream>
#include <map>
extern "C" int hexen_pointwise_sme(const float*,const float*,float*,size_t,size_t,size_t);

extern "C" int hexen_corr_sme(const float*,const float*,float*,size_t,size_t);
namespace flow_lab {
struct Neu {
    using Vec=std::vector<float>;
    static constexpr int coarse=16*24, fine=32*48;
    struct Stage {
        void* ptr[3]{};
        size_t bytes[3]{};
        Quant quant[3]{};
        int count=0;
    };
    void* ctx;
    FlowInvoke call;
    int sme;
    int iterations;
    double device_ms=0, corr_ms=0;
    std::map<std::string,Stage> stages;
    returnal_fast::ThreadPool pool{4};
    Vec norms, corr, tx, ty, low[2], high[2], msg[2], f[2], context, state, flow, guide;
    // Finite, bounded inputs to GELU and weights to softmax. Cache the
    // 16-bit activation transfer function once for each pair of stages.
    std::map<std::string,std::vector<uint16_t>> gelu;
    explicit Neu(const fs::path& dir,void* contextPtr,FlowInvoke fn,int use_sme,int n):
        ctx(contextPtr),call(fn),sme(use_sme),iterations(n),norms(10*192),corr(fine*fine),
        tx(fine*128),ty(fine*128),context(fine*64),state(fine*64),flow(fine*2),guide(384*256*2) {
        if(!fn || !ctx || n<1 || n>8 || (sme && !IsProcessorFeaturePresent(PF_ARM_SME_INSTRUCTIONS_AVAILABLE)))
            throw std::runtime_error("Unsupported motion configuration");
        std::ifstream affine(dir/"norm.raw",std::ios::binary);
        if(!affine.read(reinterpret_cast<char*>(norms.data()),norms.size()*4))
            throw std::runtime_error("Missing NeuFlow host parameters");
        for(float x:norms) if(!std::isfinite(x)) throw std::runtime_error("Bad affine parameter");
        std::ifstream file(dir/"layout.json");
        const auto layout=Json::parse(file);
        auto bind=[&](std::string name,size_t in,size_t out,size_t extra=0) {
            auto& s=stages[name];
            s.count=extra?3:2;
            s.bytes[0]=2*in; s.bytes[1]=2*out; s.bytes[2]=2*extra;
            for(int i=0;i<s.count;++i) {
                const auto& desc=layout.at(name).at(i?"outputs":"inputs").at(i?i-1:0);
                auto& q=s.quant[i];
                q={desc.at("scale").get<float>(),desc.at("zp").get<float>()};
                if(!(q.scale>0 && q.scale<1 && q.zero>=0 && q.zero<=65535))
                    throw std::runtime_error("Invalid motion scale");
            }
            if(call(ctx,name.c_str(),s.ptr,s.bytes,s.count)!=0)
                throw std::runtime_error("NeuFlow ION layout mismatch");
        };
        bind("backbone",384*256*3,fine*192,coarse*190);
        bind("hint",384*256*3,fine*128);
        for(int i=0;i<2;++i) {
            low[i].resize(fine*192); high[i].resize(coarse*192);
            msg[i].resize(coarse*192); f[i].resize(fine*128);
            auto suffix=std::to_string(i);
            bind("att"+suffix,coarse*384,coarse*192);
            bind("expand"+suffix,coarse*384,coarse*384);
            bind("reduce"+suffix,coarse*384,coarse*192);
        }
        bind("iter16",coarse*212,coarse*66);
        bind("iter8",fine*212,fine*66);
        bind("feat1",fine*256,fine*128); bind("feat2",fine*128,fine*128);
        bind("ctx1",fine*128,fine*64); bind("ctx2",fine*64,fine*64);
        bind("up",fine*130,fine*576);
        for(auto key : {"expand0","expand1","feat1","ctx1"}) {
            auto dst=std::string(key)=="expand0"?"reduce0":std::string(key)=="expand1"?"reduce1":
                     std::string(key)=="feat1"?"feat2":"ctx2";
            auto& lut=gelu[key];
            lut.resize(65536);
            for(int i=0;i<65536;++i) {
                float x=stages.at(key).quant[1].decode(uint16_t(i));
                lut[i]=stages.at(dst).quant[0].encode(x*.5f*std::erfc(-x*.7071067812f));
            }
        }
    }
    template<class F> void each(int n,F fn) {
        pool.compose_rows(n,[&](int,int lo,int hi){for(int i=lo;i<hi;++i) fn(i);});
    }
    static uint16_t* buf(Stage& s,int i=0) { return static_cast<uint16_t*>(s.ptr[i]); }
    Stage& run(const std::string& name) {
        auto& s=stages.at(name);
        double ms=call(ctx,name.c_str(),s.ptr,s.bytes,s.count);
        if(ms<0) throw std::runtime_error("NeuFlow HTP execution failed");
        device_ms+=ms;
        return s;
    }
    static void encode(uint16_t* p,const float* src,int n,Quant q) {
        int j=0;
        for(;j+4<=n;j+=4) {
            auto x=vfmaq_n_f32(vdupq_n_f32(q.zero),vld1q_f32(src+j),1.f/q.scale);
            vst1_u16(p+j,vqmovun_s32(vcvtnq_s32_f32(x)));
        }
        for(;j<n;++j) p[j]=q.encode(src[j]);
    }
    static void decode(float* p,const uint16_t* src,int n,Quant q) {
        int j=0;
        for(;j+4<=n;j+=4) {
            auto x=vcvtq_f32_u32(vmovl_u16(vld1_u16(src+j)));
            vst1q_f32(p+j,vmulq_n_f32(vsubq_f32(x,vdupq_n_f32(q.zero)),q.scale));
        }
        for(;j<n;++j) p[j]=q.decode(src[j]);
    }
    Stage& activate(const std::string& a,const std::string& b) {
        auto& src=run(a);
        auto& dst=stages.at(b);
        auto table=gelu.at(a).data();
        auto u=buf(src,1),v=buf(dst);
        each(int(dst.bytes[0]/2),[&](int i){v[i]=table[u[i]];});
        return run(b);
    }
    void backbone(const uint8_t* image,int w,int h,int side) {
        auto& s=stages.at("backbone");
        auto dst=buf(s);
        each(256,[&](int y){
            for(int x=0;x<384;++x) {
                BilinearSample sample((x+.5f)*w/384-.5f,(std::min(y,239)+.5f)*h/240-.5f,w,h);
                auto bgr=sample.pixel(image)*(1.f/255);
                for(int k=0;k<3;++k) dst[3*(y*384+x)+k]=s.quant[0].encode(bgr[k]);
            }
        });
        if(!side) {
            auto& hint=stages.at("hint");
            std::memcpy(buf(hint),dst,hint.bytes[0]);
            run("hint");
        }
        run("backbone");
        each(fine,[&](int i){
            decode(&low[side][i*192],buf(s,1)+192*i,192,s.quant[1]);
            if(i<coarse) {
                float* t=&high[side][i*192];
                decode(t,buf(s,2)+190*i,190,s.quant[2]);
                t[190]=float(i/24-8); t[191]=float(i%24-12);
            }
        });
    }
    void transform() {
        for(int layer=0;layer<2;++layer) {
            auto k=std::to_string(layer);
            for(int side=0;side<2;++side) {
                auto& att=stages.at("att"+k);
                auto& ff=stages.at("expand"+k);
                each(coarse,[&](int i){
                    auto dst=buf(att)+384*i;
                    encode(dst,&high[side][i*192],192,att.quant[0]);
                    encode(dst+192,&high[1-side][i*192],192,att.quant[0]);
                });
                run("att"+k);
                auto norm=[&](Stage& s,int i,int part,float* t){
                    auto params=norms.data()+192*(4*layer+2*part);
                    decode(t,buf(s,1)+i*192,192,s.quant[1]);
                    float mean=0,var=0;
                    for(int j=0;j<192;++j) mean+=t[j];
                    mean/=192;
                    for(int j=0;j<192;++j) var+=(t[j]-mean)*(t[j]-mean);
                    float inv=1.f/std::sqrt(var/192+1.e-5f);
                    for(int j=0;j<192;++j) t[j]=(t[j]-mean)*inv*params[j]+params[j+192];
                };
                each(coarse,[&](int i){
                    float t[192];
                    norm(att,i,0,t);
                    encode(buf(ff)+384*i,&high[side][i*192],192,ff.quant[0]);
                    encode(buf(ff)+384*i+192,t,192,ff.quant[0]);
                });
                auto& out=activate("expand"+k,"reduce"+k);
                each(coarse,[&](int i){
                    auto p=&msg[side][i*192];
                    norm(out,i,1,p);
                    for(int j=0;j<192;++j) p[j]+=high[side][i*192+j];
                });
            }
            for(int side=0;side<2;++side) high[side].swap(msg[side]);
        }
        each(coarse,[&](int i){
            for(int side=0;side<2;++side) {
                auto v=&high[side][192*i];
                for(int j=0;j<192;++j) v[j]=v[j]*norms[8*192+j]+norms[9*192+j];
                std::copy_n(v+64,128,&f[side][i*128]);
                if(!side) for(int j=0;j<64;++j) context[i*64+j]=std::max(0.f,v[j]);
            }
        });
    }

    // Compute the correlation once per pyramid level. Reuse it for both
    // the initial correspondence softmax and every recurrent lookup.
    void correlations(int n) {
        double t=now_ms();
        if(sme>=2) {
            // Each 32-column panel is contiguous for all 128 reduction steps.
            each(n/32,[&](int block){
                for(int k=0;k<128;++k) for(int i=0;i<32;++i) {
                    int in=(32*block+i)*128+k, out=(128*block+k)*32+i;
                    tx[out]=f[0][in];
                    ty[out]=f[1][in];
                }
            });
            int bands=sme==2?1:2;
            std::atomic<bool> ok{true};
            auto multiply=[&](int id,int){
                if(id>=bands) return;
                int rows=n/bands;
                if(!hexen_corr_sme(tx.data()+id*rows*128,ty.data(),corr.data()+id*rows*n,rows,n))
                    ok=false;
            };
            if(bands==1) multiply(0,1);
            else pool.parallel_for(multiply);
            if(!ok) throw std::runtime_error("SME streaming vector length unavailable");
        } else if(sme) {
            each(128,[&](int k){
                for(int i=0;i<n;++i) {
                    tx[k*n+i]=f[1][128*i+k];
                    ty[k*n+i]=f[0][128*i+k];
                }
            });
            if(!hexen_pointwise_sme(tx.data(),ty.data(),corr.data(),n,128,n))
                throw std::runtime_error("SME streaming vector length unavailable");
        } else {
            each(n,[&](int i) {
                for(int j=0;j<n;++j) {
                    auto acc=vdupq_n_f32(0.f);
                    for(int k=0;k<128;k+=4)
                        acc=vfmaq_f32(acc,vld1q_f32(&f[0][128*i+k]),vld1q_f32(&f[1][128*j+k]));
                    corr[n*i+j]=vaddvq_f32(acc);
                }
            });
        }
        each(n,[&](int i){
            auto row=&corr[n*i];
            for(int j=0;j<n;++j) row[j]*=.08838834765f;
            if(n!=coarse) return;
            float peak=*std::max_element(row,row+n);
            float sx=0,sy=0,sum=0;
            for(int j=0;j<n;++j) {
                float a=std::exp(row[j]-peak);
                sx+=a*(j%24); sy+=a*(j/24); sum+=a;
            }
            flow[2*i]=sx/sum-i%24;
            flow[2*i+1]=sy/sum-i/24;
        });
        corr_ms+=now_ms()-t;
    }
    void refine(int w,int h,int reps) {
        int n=w*h;
        correlations(n);
        std::fill_n(state.data(),64*n,0.f);
        std::string name=w==24?"iter16":"iter8";
        auto& stage=stages.at(name);
        for(int pass=0;pass<reps;++pass) {
            each(n,[&](int i){
                const float x=i%w+flow[2*i], y=i/w+flow[2*i+1];
                int u=int(std::floor(x)),v=int(std::floor(y));
                float dx=x-u, dy=y-v;
                auto row=&corr[n*i];
                auto get=[&](int j,int k) {
                    return unsigned(j)<unsigned(w) && unsigned(k)<unsigned(h)?row[k*w+j]:0.f;
                };
                float values[212];
                int count=0;
                // Upstream uses meshgrid(indexing="ij") with X first.
                for(int a=u-4;a<=u+4;++a) for(int b=v-4;b<=v+4;++b) {
                    float top=get(a,b)*(1-dx)+get(a+1,b)*dx;
                    float bot=get(a,b+1)*(1-dx)+get(a+1,b+1)*dx;
                    values[count++]=top+(bot-top)*dy;
                }
                std::copy_n(&context[i*64],64,values+81);
                std::copy_n(&state[i*64],64,values+145);
                values[209]=flow[2*i]; values[210]=flow[2*i+1]; values[211]=4;
                encode(buf(stage)+i*212,values,212,stage.quant[0]);
            });
            run(name);
            each(n,[&](int i){
                float t[66];
                decode(t,buf(stage,1)+66*i,66,stage.quant[1]);
                flow[i*2]+=t[0]; flow[i*2+1]+=t[1];
                if(pass+1<reps) for(int j=0;j<64;++j) state[64*i+j]=std::clamp(t[j+2],-4.f,4.f);
            });
        }
    }
    void merge() {
        for(int side=0;side<3;++side) {
            bool ctx=side==2;
            int c=ctx?64:128;
            std::string key=ctx?"ctx":"feat";
            auto& first=stages.at(key+"1");
            each(fine,[&](int i){
                int parent=(i/96)*24+(i%48)/2;
                float values[256];
                auto l=&low[side%2][192*i+(ctx?0:64)];
                auto h=&high[side%2][192*parent+(ctx?0:64)];
                for(int j=0;j<c;++j) {
                    values[j]=ctx?std::max(l[j],0.f):l[j];
                    values[j+c]=ctx?std::max(h[j],0.f):h[j];
                }
                if(ctx) for(int j=0;j<2;++j) guide[i*2+j]=flow[parent*2+j]*2;
                encode(buf(first)+2*c*i,values,c*2,first.quant[0]);
            });
            auto& last=activate(key+"1",key+"2");
            auto out=ctx?context.data():f[side].data();
            each(fine,[&](int i){decode(out+i*c,buf(last,1)+i*c,c,last.quant[1]);});
        }
        std::copy_n(guide.data(),fine*2,flow.data());
    }
    void expand(float* field) {
        auto& hint=stages.at("hint");
        auto& up=stages.at("up");
        each(fine,[&](int i){
            float inp[130]={flow[i*2],flow[i*2+1]};
            decode(inp+2,buf(hint,1)+128*i,128,hint.quant[1]);
            encode(buf(up)+130*i,inp,130,up.quant[0]);
        });
        run("up");
        each(fine,[&](int i){
            float u[9]={},v[9]={};
            for(int k=0;k<9;++k) {
                int x=i%48+k%3-1,y=i/48+k/3-1;
                if(unsigned(x)<48 && unsigned(y)<32) {
                    u[k]=8*flow[2*(y*48+x)]; v[k]=8*flow[2*(y*48+x)+1];
                }
            }
            auto logits=buf(up,1)+i*576;
            for(int j=0;j<64;++j) {
                uint16_t peak=0;
                for(int k=0;k<9;++k) peak=std::max(peak,logits[k*64+j]);
                float sx=0,sy=0,sum=0;
                for(int k=0;k<9;++k) {
                    float p=std::exp((int(logits[k*64+j])-peak)*up.quant[1].scale);
                    sum+=p; sx+=p*u[k]; sy+=p*v[k];
                }
                int at=(i/48*8+j/8)*384+(i%48*8+j%8);
                guide[2*at]=sx/sum; guide[2*at+1]=sy/sum;
            }
        });
        each(256,[&](int y){
            for(int x=0;x<384;++x) {
                int i=y*384+x;
                BilinearSample p(x-.5f*guide[2*i],y-.5f*guide[2*i+1],384,256);
                auto dst=field+5*i;
                dst[0]=.5f*p.fetch<2>(guide.data());
                dst[1]=.5f*p.fetch<2>(guide.data()+1);
                dst[2]=-dst[0]; dst[3]=-dst[1]; dst[4]=.5f;
            }
        });
    }
    void infer(const uint8_t* a,const uint8_t* b,int w,int h,float* field) {
        device_ms=corr_ms=0;
        backbone(b,w,h,0);
        backbone(a,w,h,1);
        transform();
        refine(24,16,1);
        merge();
        refine(48,32,iterations);
        expand(field);
    }
};
} // namespace flow_lab

extern "C" __declspec(dllexport) flow_lab::Neu* neu_open(const wchar_t* dir,void* ctx,FlowInvoke fn,int sme,int n) {
    try { return new flow_lab::Neu(dir,ctx,fn,sme,n); }
    catch(const std::exception& e) { std::cerr<<e.what()<<std::endl; return nullptr; }
}
extern "C" __declspec(dllexport) void neu_close(flow_lab::Neu* net) { delete net; }
extern "C" __declspec(dllexport) double neu_pair(flow_lab::Neu* net,const uint8_t* a,const uint8_t* b,
                                                int w,int h,float* field,double* corr) {
    if(!net || !a || !b || w<24 || h<24 || w>8192 || h>8192 || !field || !corr) return -1;
    try {
        net->infer(a,b,w,h,field);
        *corr=net->corr_ms;
        return net->device_ms;
    } catch(...) { return -1; }
}
