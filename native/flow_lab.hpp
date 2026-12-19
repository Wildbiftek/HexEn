#pragma once
// ARM64 research bridge, built only for HEXEN_FLOW_LAB. All image buffers
// are tightly packed 960x600 BGRA8. Motion lives on the unpadded proxy.
#include "returnal_fast_pool.hpp"
#include <arm_neon.h>

namespace flow_lab {
constexpr int W = 960, H = 600;

struct BilinearSample {
    int a, b, c, d;
    float u, v;
    BilinearSample(float x, float y, int w, int h) {
        x = std::clamp(x, 0.f, float(w-1));
        y = std::clamp(y, 0.f, float(h-1));
        const int i = int(x), j = int(y);
        a = j*w + i;
        b = a + (i+1 < w);
        c = a + (j+1 < h ? w : 0);
        d = c + (b-a);
        u = x-i;
        v = y-j;
    }
    template<class T> T blend(T l, T r, T s, T t) const {
        T top = l + (r-l)*u;
        return top + (s + (t-s)*u - top)*v;
    }
    template<int stride> float fetch(const float* p) const {
        return blend(p[a*stride], p[b*stride], p[c*stride], p[d*stride]);
    }
    static float32x4_t rgb(const uint8_t* p) {
        uint32_t word;
        std::memcpy(&word,p,4);
        return vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(word))))));
    }
    float32x4_t pixel(const uint8_t* p) const {
        return blend(rgb(p+4*a),rgb(p+4*b),rgb(p+4*c),rgb(p+4*d));
    }
};

struct Quant {
    float scale, zero;
    uint16_t encode(float x) const {
        return vqmovun_s32(vcvtnq_s32_f32(vdupq_n_f32(x/scale+zero)))[0];
    }
    float decode(uint16_t x) const { return (float(x)-zero)*scale; }
};

struct Trial {
    const int w,h,rows,n;
    returnal_fast::ThreadPool pool{4};
    std::vector<float> pair[2],state;
    std::vector<uint16_t> input,output;
    explicit Trial(int width) : w(width),h(w*5/8),rows(w*2/3),n(w*rows),
        state(n*13),input(n*28),output(n*13) {
        for (auto& img : pair) img.resize(n*7);
    }

    // Match the reference's half-pixel flow resize, border warp and RGB
    // agreement check. Blend the endpoints directly for unreliable pixels.
    void compose(const uint8_t* a,const uint8_t* b,const float* field,uint8_t* dst) {
        const float sx=float(W-1)/(w-1), sy=float(H-1)/(h-1);
        pool.compose_rows(H,[&](int,int lo,int hi) {
            for (int y=lo;y<hi;++y) for (int x=0;x<W;++x) {
                const int i=(y*W+x)*4;
                auto p=BilinearSample::rgb(a+i), q=BilinearSample::rgb(b+i);
                auto sum=[](float32x4_t t){return vaddvq_f32(vsetq_lane_f32(0.f,vabsq_f32(t),3));};
                float e=sum(p-q);
                auto out=(p+q)*.5f;
                if (e>6.f) {
                    BilinearSample s((x+.5f)*w/W-.5f,(y+.5f)*h/H-.5f,w,h);
                    auto get=[&](int j){return vld1q_f32(field+5*j);};
                    auto flow=s.blend(get(s.a),get(s.b),get(s.c),get(s.d));
                    auto l=BilinearSample(x+sx*flow[0],y+sy*flow[1],W,H).pixel(a);
                    auto r=BilinearSample(x+sx*flow[2],y+sy*flow[3],W,H).pixel(b);
                    if (sum(l-r)<e+12.f) out=r+(l-r)*s.fetch<5>(field+4);
                }
                auto bytes=vqmovn_u16(vcombine_u16(vqmovn_u32(vcvtnq_u32_f32(out)),vdup_n_u16(0)));
                uint32_t word=vget_lane_u32(vreinterpret_u32_u8(bytes),0);
                std::memcpy(dst+i,&word,4);
            }
        });
    }

    // IFRNet-S. Keep both feature pyramids in their original quantized layout.
    // Decode only the four neighbors used at each warped feature location.
    std::vector<uint16_t> features[2];
    double ifr(void* ctx,FlowInvoke exec,const Quant* enc,
               const uint8_t* a,const uint8_t* b,float* field) {
        double elapsed=0;
        const int channels[]={24,36,54,72};
        int base[5]={};
        for (int i=0;i<4;++i) base[i+1]=base[i]+(n>>(2*(i+1)))*channels[i];
        double means[4]={};
        pool.compose_rows(rows,[&](int band,int lo,int hi) {
            double sum=0;
            for (int y=lo;y<hi;++y) for (int x=0;x<w;++x) {
                BilinearSample s((x+.5f)*W/w-.5f,(std::min(y,h-1)+.5f)*H/h-.5f,W,H);
                for (int side=0;side<2;++side) {
                    auto rgb=s.pixel(side?b:a)*(1.f/255.f);
                    for (int c=0;c<3;++c) {
                        pair[side][3*(y*w+x)+c]=rgb[2-c];
                        sum+=rgb[2-c];
                    }
                }
            }
            means[band]=sum;
        });
        float mean=float((means[0]+means[1]+means[2]+means[3])/(6*n));
        for (int side=0;side<2;++side) {
            auto& feat=features[side];
            feat.resize(base[4]);
            pool.compose_rows(rows,[&](int,int lo,int hi) {
                for (int i=lo*w*3;i<hi*w*3;++i)
                    input[i]=enc[0].encode(pair[side][i]-mean);
            });
            void* ptr[]={input.data(),&feat[base[0]],&feat[base[1]],&feat[base[2]],&feat[base[3]]};
            size_t bytes[]={size_t(n)*6,0,0,0,0};
            for (int i=0;i<4;++i) bytes[1+i]=size_t(base[i+1]-base[i])*2;
            double ms=exec(ctx,"encoder",ptr,bytes,5);
            if (!(ms>=0)) throw std::runtime_error("IFR encoder failed");
            elapsed+=ms;
        }
        const char* names[]={"decode1","decode2","decode3","decode4"};
        std::vector<float>* prev=&state;
        std::vector<float>* next=&pair[0];
        for (int k=3;k>=0;--k) {
            int tw=w>>(k+1), th=rows>>(k+1), ch=channels[k];
            int ni=k==3?145:3*ch+4, no=k?channels[k-1]+4:8;
            auto src=enc[5+(3-k)*2], dst=enc[6+(3-k)*2], feat=enc[1+k];
            pool.compose_rows(th,[&](int,int lo,int hi) {
                for (int y=lo;y<hi;++y) for (int x=0;x<tw;++x) {
                    int i=y*tw+x;
                    auto p=input.data()+i*ni;
                    auto motion=prev->data()+i*4;
                    if (k!=3) {
                        for (int c=0;c<ch;++c) p[c]=src.encode(enc[4+(3-k)*2].decode(output[i*(ch+4)+4+c]));
                        p+=ch;
                    }
                    for (int side=0;side<2;++side) {
                        auto f=features[side].data()+base[k];
                        BilinearSample s(x+(k==3?0:motion[2*side]),y+(k==3?0:motion[2*side+1]),tw,th);
                        for (int c=0;c<ch;++c) {
                            auto get=[&](int j){return feat.decode(f[j*ch+c]);};
                            p[c]=src.encode(s.blend(get(s.a),get(s.b),get(s.c),get(s.d)));
                        }
                        p+=ch;
                    }
                    if (k==3) p[0]=src.encode(.5f);
                    else for (int c=0;c<4;++c) p[c]=src.encode(motion[c]);
                }
            });
            void* ptr[]={input.data(),output.data()};
            size_t bytes[]={size_t(tw)*th*ni*2,size_t(tw)*th*no*8};
            double ms=exec(ctx,names[k],ptr,bytes,2);
            if (!(ms>=0)) throw std::runtime_error("IFR decoder failed");
            elapsed+=ms;
            pool.compose_rows(th*2,[&](int,int lo,int hi) {
                for (int y=lo;y<hi;++y) for (int x=0;x<tw*2;++x) {
                    int i=y*tw*2+x;
                    BilinearSample s(x*.5f-.25f,y*.5f-.25f,tw,th);
                    for (int c=0;c<4;++c) {
                        float v=dst.decode(output[i*no+c]);
                        if (k!=3) v+=2*s.fetch<4>(prev->data()+c);
                        if (k) (*next)[i*4+c]=v;
                        else field[i*5+c]=v;
                    }
                    if (!k) field[i*5+4]=1.f/(1.f+std::exp(-dst.decode(output[i*no+4])));
                }
            });
            std::swap(prev,next);
        }
        return elapsed;
    }

    double infer(void* ctx,FlowInvoke exec,const Quant* enc,int levels,
                 const uint8_t* a,const uint8_t* b,float* field) {
        double elapsed=0;
        auto run=[&](const char* name,int in,int out) {
            void* ptr[]={input.data(),output.data()};
            size_t bytes[]={size_t(in)*2,size_t(out)*2};
            double ms=exec(ctx,name,ptr,bytes,2);
            if (!(ms>=0)) throw std::runtime_error("Motion inference failed");
            elapsed+=ms;
        };
        for (int side=0;side<2;++side) {
            float* img=pair[side].data();
            pool.compose_rows(rows,[&](int,int lo,int hi) {
                for (int y=lo;y<hi;++y) for (int x=0;x<w;++x) {
                    int i=y*w+x;
                    BilinearSample s((x+.5f)*W/w-.5f,(std::min(y,h-1)+.5f)*H/h-.5f,W,H);
                    auto rgb=s.pixel(side?b:a)*(1.f/255.f);
                    for (int c=0;c<3;++c) {
                        img[7*i+c]=rgb[2-c];
                        input[3*i+c]=enc[0].encode(rgb[2-c]);
                    }
                }
            });
            run("enc",3*n,4*n);
            pool.compose_rows(rows,[&](int,int lo,int hi) {
                for (int i=lo*w;i<hi*w;++i)
                    for (int c=0;c<4;++c) img[7*i+3+c]=enc[1].decode(output[4*i+c]);
            });
        }
        const char* names[]={"level0","level1","level2","level3"};
        for (int k=0;k<levels;++k) {
            int scale=8>>k, tw=w/scale, th=rows/scale, channels=k?28:15;
            Quant src=enc[2+2*k], dst=enc[3+2*k];
            pool.compose_rows(th,[&](int,int lo,int hi) {
                for (int y=lo;y<hi;++y) for (int x=0;x<tw;++x) {
                    // At even reduction factors each target uses exactly four
                    // full-resolution texels. Warp only those texels.
                    int sideLen=scale==1?1:2;
                    int offset=(scale-1)/2;
                    float t[28]={};
                    for (int j=0;j<sideLen;++j) for (int i=0;i<sideLen;++i) {
                        int xx=x*scale+offset+i, yy=y*scale+offset+j;
                        int id=yy*w+xx;
                        auto f=&state[id*13];
                        for (int side=0;side<2;++side) {
                            auto img=pair[side].data();
                            BilinearSample s(xx+(k?f[2*side]:0),yy+(k?f[2*side+1]:0),w,rows);
                            for (int c=0;c<3;++c) t[3*side+c]+=s.fetch<7>(img+c);
                            auto get=[&](int d){return vld1q_f32(img+7*d+3);};
                            auto q=t+6+4*side;
                            vst1q_f32(q,vld1q_f32(q)+s.blend(get(s.a),get(s.b),get(s.c),get(s.d)));
                        }
                        if (k) {
                            for (int c=0;c<9;++c) t[15+c]+=f[4+c];
                            for (int c=0;c<4;++c) t[24+c]+=f[c]/scale;
                        }
                    }
                    t[14]=.5f*sideLen*sideLen;
                    for (int c=0;c<channels;++c)
                        input[(y*tw+x)*channels+c]=src.encode(t[c]/(sideLen*sideLen));
                }
            });
            run(names[k],tw*th*channels,tw*th*13);
            pool.compose_rows(rows,[&](int,int lo,int hi) {
                for (int y=lo;y<hi;++y) for (int x=0;x<w;++x) {
                    BilinearSample s((x+.5f)/scale-.5f,(y+.5f)/scale-.5f,tw,th);
                    float* f=&state[(y*w+x)*13];
                    for (int c=0;c<(k+1==levels?5:13);++c) {
                        auto get=[&](int i){return dst.decode(output[13*i+c]);};
                        float v=s.blend(get(s.a),get(s.b),get(s.c),get(s.d));
                        f[c]=c>=4?v:(k?f[c]:0)+v*scale;
                    }
                    if (k+1==levels) {
                        auto p=field+5*(y*w+x);
                        std::copy_n(f,4,p);
                        p[4]=1.f/(1.f+std::exp(-f[4]));
                    }
                }
            });
        }
        return elapsed;
    }
};
} // namespace flow_lab

// Sparse source-only test for centered roll. Fit on one grid and require
// independent agreement in all quadrants. No generated or target image input.
extern "C" __declspec(dllexport) float flow_roll(const uint8_t* a,const uint8_t* b) {
    using namespace flow_lab;
    if (!a || !b) return 0;
    auto error=[&](float angle,int x,int y) {
        float c=std::cos(angle),s=std::sin(angle);
        int xx=int(c*x-s*y+W/2+.5f),yy=int(s*x+c*y+H/2+.5f);
        int i=(y+H/2)*W+x+W/2, j=yy*W+xx;
        int e=0;
        for (int k=0;k<3;++k) e+=std::abs(int(a[4*i+k])-int(b[4*j+k]));
        return std::min(e,96);
    };
    int best=INT_MAX;
    float roll=0;
    for (int k=-20;k<=20;++k) {
        int sum=0;
        float angle=k*.004f;
        for (int y=-225;y<=225;y+=90)
            for (int x=-405;x<=405;x+=90)
                sum+=error(angle,x,y);
        if (sum<best) { best=sum; roll=angle; }
    }
    if (!roll) return 0;
    const float initial=roll;
    for (int k : {-3,-2,-1,1,2,3}) {
        float angle=initial+k*.001f;
        int sum=0;
        for (int y=-225;y<=225;y+=90)
            for (int x=-405;x<=405;x+=90)
                sum+=error(angle,x,y);
        if (sum<best) { best=sum; roll=angle; }
    }
    for (int sx : {-1,1}) for (int sy : {-1,1}) {
        int still=0,rotated=0;
        for (int x=80;x<=420;x+=68) for (int y=60;y<=240;y+=60) {
            still+=error(0,x*sx,y*sy);
            rotated+=error(roll,x*sx,y*sy);
        }
        if (still<24*6 || rotated*2>still) return 0;
    }
    return roll;
}

// Analytic reference for the roll detector. Compare a rigid background
// warp to the learned fields with the same endpoint disagreement guard.
extern "C" __declspec(dllexport) int flow_rotate(flow_lab::Trial* t,float angle,
        const uint8_t* a,const uint8_t* b,uint8_t* dst) {
    using namespace flow_lab;
    if (!t || !a || !b || !dst || !std::isfinite(angle) || std::abs(angle)>.09f) return -1;
    const float cs=std::cos(angle*.5f),sn=std::sin(angle*.5f);
    try {
        t->pool.compose_rows(H,[&](int,int lo,int hi) {
            for (int y=lo;y<hi;++y) for (int x=0;x<W;++x) {
                int i=(y*W+x)*4;
                auto p=BilinearSample::rgb(a+i),q=BilinearSample::rgb(b+i);
                auto sum=[](float32x4_t t){return vaddvq_f32(vsetq_lane_f32(0.f,vabsq_f32(t),3));};
                float e=sum(p-q);
                if (e>6.f) {
                    float u=x-W/2,v=y-H/2;
                    auto l=BilinearSample(W/2+cs*u+sn*v,H/2+cs*v-sn*u,W,H).pixel(a);
                    auto r=BilinearSample(W/2+cs*u-sn*v,H/2+cs*v+sn*u,W,H).pixel(b);
                    if (sum(l-r)<e+12.f) { p=l; q=r; }
                }
                auto bytes=vqmovn_u16(vcombine_u16(vqmovn_u32(vcvtnq_u32_f32((p+q)*.5f)),vdup_n_u16(0)));
                uint32_t word=vget_lane_u32(vreinterpret_u32_u8(bytes),0);
                std::memcpy(dst+i,&word,4);
            }
        });
        return 0;
    } catch (...) { return -1; }
}

extern "C" __declspec(dllexport) flow_lab::Trial* flow_create(int width) {
    if (width!=192 && width!=384) return nullptr;
    try { return new flow_lab::Trial(width); } catch (...) { return nullptr; }
}
extern "C" __declspec(dllexport) void flow_close(flow_lab::Trial* t) { delete t; }
extern "C" __declspec(dllexport) double flow_render(flow_lab::Trial* t,void* ctx,FlowInvoke exec,
        const flow_lab::Quant* scales,int levels,const uint8_t* a,const uint8_t* b,float* field,uint8_t* out) {
    if (!t || !a || !b || !field || !out || levels< -1 || levels>4) return -1;
    if (levels && (!ctx || !exec || !scales)) return -1;
    try {
        double ms=levels==-1?t->ifr(ctx,exec,scales,a,b,field):
                  levels?t->infer(ctx,exec,scales,levels,a,b,field):0;
        t->compose(a,b,field,out);
        return ms;
    } catch (...) { return -1; }
}
