#pragma once
#include <algorithm>
#include <arm_neon.h>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include "returnal_fast_pool.hpp"
#include "motion_field.hpp"

namespace hexen::midpoint {
using Pixel = uint32_t;
using Buffer = std::vector<Pixel>;

inline constexpr int tile = 24;
struct Shift {
    int x=0, y=0, fx=0, fy=0;
    bool candidate=false, exact=false;
    uint16_t error=0;
    // fx/fy select the second tap. Its weight is normally 1/2.
    bool quarter_x=false, quarter_y=false, filtered=false;
};

inline bool exact_tile(const Buffer& a,const Buffer& b,int w,int h,int x,int y,Shift pan) {
    const int mx=std::abs(pan.x)+std::abs(pan.fx),my=std::abs(pan.y)+std::abs(pan.fy);
    if(!(mx || my) || x<mx || y<my || x+tile+mx>w || y+tile+my>h) return false;
    const int offset=pan.y*w+pan.x;
    // Verify both ends of each fractional tap, including the halo.
    const int extra=pan.fy*w+pan.fx;
    for(int row=y-std::max(0,pan.fy);row<y+tile-std::min(0,pan.fy);++row) {
        const int p=row*w+x-std::max(0,pan.fx);
        if(std::memcmp(a.data()+p-offset,b.data()+p+offset+extra,
                       (tile+std::abs(pan.fx))*sizeof(Pixel))) return false;
    }
    return true;
}

// Symmetric search. Estimate half the displacement directly in midpoint
// space, without reading the held-out frame or depending on game vectors.
inline Shift search(const Pixel* a, const Pixel* b, int w, int h, int x, int y) {
    Shift best;
    int score=INT_MAX;
    auto test=[&](int dx,int dy) {
        const int offset=dy*w+dx;
        if (x-std::abs(dx)<0 || x+std::abs(dx)+tile>w ||
            y-std::abs(dy)<0 || y+std::abs(dy)+tile>h) return;
        uint16x8_t sad=vdupq_n_u16(0);
        for (int row=2;row<tile;row+=5) {
            const int i=(y+row)*w+x;
            for (int col : {2,10,18}) {
                auto l=vreinterpretq_u8_u32(vld1q_u32(a+i+col-offset));
                auto r=vreinterpretq_u8_u32(vld1q_u32(b+i+col+offset));
                sad=vpadalq_u8(sad,vabdq_u8(l,r));
            }
        }
        const int cost=vaddlvq_u16(sad)+12*(std::abs(dx)+std::abs(dy));
        if (cost<score) {score=cost; best={dx,dy};}
    };
    test(0,0);
    if(score<180) return {};
    for(int dy=-16;dy<=16;dy+=4)
        for(int dx=-16;dx<=16;dx+=4) test(dx,dy);
    for(int step : {2,1}) {
        const auto base=best;
        for(int j=-step;j<=step;j+=step)
            for(int i=-step;i<=step;i+=step)
                if(i || j) test(base.x+i,base.y+j);
    }
    return score>180*24 ? Shift{} : best;
}

inline uint8x16_t sample8(const Pixel* p,int x,int y,bool qx=false,bool qy=false) {
    auto row=[&](const Pixel* q) {
        auto a=vreinterpretq_u8_u32(vld1q_u32(q));
        if(!x) return a;
        auto b=vrhaddq_u8(a,vreinterpretq_u8_u32(vld1q_u32(q+x)));
        return qx?vrhaddq_u8(a,b):b;
    };
    auto a=row(p);
    if(!y) return a;
    auto b=vrhaddq_u8(a,row(p+y));
    return qy?vrhaddq_u8(a,b):b;
}

// Score 16 widely separated landmarks in endpoint space. Searching
// every integer offset here avoids aliasing the 4-pixel local search
// lattice. Cap each landmark so a moving foreground cannot dominate.
inline int difference(uint8x16_t a,uint8x16_t b) {
    return vaddlvq_u8(vabdq_u8(a,b));
}

inline void split_quarter(int q,int& whole,int& sign,bool& quarter) {
    whole=(q+(q>0?1:-1))/4;
    const int rest=q-4*whole;
    sign=(rest>0)-(rest<0);
    quarter=std::abs(rest)==1;
}

// Estimate centered roll between endpoints. The fit and the validation use
// different landmarks. A translating foreground must not steer the camera.
inline float roll_hint(const Buffer& a,const Buffer& b,int w,int h) {
    if(w<192 || h<144 || w>4*h || h>4*w) return 0;
    // Reject localized animation before any angular search. This is the
    // same minimum-change condition as the independent validation below.
    int baseline[4]={};
    int quadrant=0;
    for(int sx : {-1,1}) for(int sy : {-1,1}) {
        int& still=baseline[quadrant++];
        for(int i=0;i<6;++i) for(int j=1;j<=4;++j) {
            int p=(sy*(j*h/10)+h/2)*w+sx*((80+68*i)*w/960)+w/2;
            int e=0;
            for(int k : {0,8,16}) e+=std::abs(int((a[p]>>k)&255)-int((b[p]>>k)&255));
            still+=std::min(e,96);
        }
        if(still<144) return 0;
    }
    auto score=[&](float angle,bool verify) {
        const float cs=std::cos(angle), sn=std::sin(angle);
        auto error=[&](int x,int y) {
            const int xx=int(cs*x-sn*y+w/2+.5f), yy=int(sn*x+cs*y+h/2+.5f);
            if(unsigned(xx)>=unsigned(w) || unsigned(yy)>=unsigned(h)) return 96;
            Pixel l=a[(y+h/2)*w+x+w/2], r=b[yy*w+xx];
            int e=0;
            for(int k : {0,8,16}) e+=std::abs(int((l>>k)&255)-int((r>>k)&255));
            return std::min(e,96);
        };
        int sum=0;
        if(!verify) {
            for(int y=-5;y<=5;y+=2)
                for(int x=-9;x<=9;x+=2) sum+=error(x*w*3/64,y*h*3/40);
            return sum;
        }
        int index=0;
        for(int sx : {-1,1}) for(int sy : {-1,1}) {
            int rotated=0;
            for(int i=0;i<6;++i) for(int j=1;j<=4;++j)
                rotated+=error(sx*((80+68*i)*w/960),sy*(j*h/10));
            if(rotated*2>baseline[index++]) return 0;
        }
        return 1;
    };
    int raw=score(0,false);
    if(raw<60*6) return 0;
    int best=raw;
    float roll=0;
    auto test=[&](float angle) {
        int e=score(angle,false);
        if(e<best) { best=e; roll=angle; }
    };
    for(int k=1;k<=20;++k) { test(.004f*k); test(-.004f*k); }
    // On wide images refine even a zero coarse guess for sub-degree rolls.
    float coarse=roll;
    for(int k=1;k<=3;++k) { test(coarse+.001f*k); test(coarse-.001f*k); }
    if(!roll || best*3>raw*2) return 0;
    if(std::max(w,h)>1440) {
        float center=roll;
        for(int k : {-2,-1,1,2}) test(center+.00025f*k);
    }
    return score(roll,true)?roll:0;
}

inline Shift rotation_shift(float half_sine,int w,int h,int x,int y) {
    Shift v;
    split_quarter(int(std::round(4*half_sine*(h/2-y))),v.x,v.fx,v.quarter_x);
    split_quarter(int(std::round(4*half_sine*(x-w/2))),v.y,v.fy,v.quarter_y);
    v.filtered=true;
    return v;
}

inline Shift pan_hint(const Buffer& a,const Buffer& b,int w,int h) {
    if(w<192 || h<144) return {};
    int points[16], n=0, raw=0;
    uint8x16_t ref[16];
    for(int j=0;j<4;++j) for(int i=0;i<4;++i) {
        int x=36+((w-72)*(i*8+((j*5+i*3+1)%7)))/32;
        int y=36+((h-72)*(j*8+((i*5+j*3+2)%7)))/32;
        const int p=y*w+x;
        auto v=sample8(a.data()+p,0,0);
        int e=difference(v,sample8(b.data()+p,0,0));
        if(e<12) continue;
        points[n]=p; ref[n++]=v;
        raw+=std::min(288,e);
    }
    if(n<8 || raw<36*n) return {};
    uint16_t scores[65*65];
    int best=raw,bx=0,by=0;
    for(int y=-32;y<=32;++y) for(int x=-32;x<=32;++x) {
        const int off=y*w+x;
        int sum=0;
        for(int k=0;k<n;++k) {
            sum+=std::min(288,difference(ref[k],sample8(b.data()+points[k]+off,0,0)));
            // Partial sums are lower bounds, including for the margin check.
            if(sum>best+36*n) break;
        }
        scores[(y+32)*65+x+32]=uint16_t(sum);
        if(sum<best) { best=sum; bx=x; by=y; }
    }
    if(best*4>raw*3 || best>n*108) return {};
    // Refine both minima before checking the margin. Otherwise a true
    // half-pixel shift can tie a distant period on only one time direction.
    int runner=INT_MAX,rx=0,ry=0;
    for(int y=-32;y<=32;++y) for(int x=-32;x<=32;++x) {
        if(std::abs(x-bx)<=2 && std::abs(y-by)<=2) continue;
        int score=scores[(y+32)*65+x+32];
        if(score<runner) { runner=score; rx=x; ry=y; }
    }
    auto refine_peak=[&](int x,int y,int& ix,int& iy,int& score) {
        if(!score) return;
        for(int j=-1;j<=1;++j) for(int i=-1;i<=1;++i) {
            if(!i && !j) continue;
            int cost=0;
            for(int k=0;k<n;++k) {
                auto t=sample8(b.data()+points[k]+y*w+x,i,j*w);
                cost+=std::min(288,difference(ref[k],t));
            }
            if(cost+n*2<score) { score=cost; ix=i; iy=j; }
        }
    };
    int hx=0,hy=0,ux=0,uy=0;
    refine_peak(bx,by,hx,hy,best);
    if(runner<=best+n*36) refine_peak(rx,ry,ux,uy,runner);
    if(runner+n*8<best) {
        std::swap(best,runner);
        bx=rx; by=ry; hx=ux; hy=uy;
    }
    if(runner<=best+n*8 || best*2>raw || best>n*72) return {};
    Shift result;
    split_quarter(2*bx+hx,result.x,result.fx,result.quarter_x);
    split_quarter(2*by+hy,result.y,result.fy,result.quarter_y);
    result.filtered=best!=0 || hx || hy;
    // Reject a plausible period that is really an exposure ramp. Check
    // the proposed symmetric warp at held-out locations, including both
    // interpolation directions, before using it as the camera model.
    if(result.filtered) {
        const int off=result.y*w+result.x;
        int supported=0;
        for(int j=0;j<4;++j) for(int i=0;i<5;++i) {
            int x=24+(w-48)*(2*i+1)/10, y=24+(h-48)*(2*j+1)/8;
            const int p=y*w+x;
            auto l=sample8(a.data()+p-off,-result.fx,-result.fy*w,result.quarter_x,result.quarter_y);
            auto r=sample8(b.data()+p+off, result.fx, result.fy*w,result.quarter_x,result.quarter_y);
            supported+=difference(l,r)<=24;
        }
        if(supported<14) return {};
        // When a filtered proposal lands on an integer midpoint the
        // native matcher can already represent it. Require broad support
        // before overriding local matches under changing illumination.
        if(!result.fx && !result.fy && supported<19) return {};
    }
    return result;
}

// Validate the actual fractional warp, independently of the landmarks.
// Refuse low-contrast matches and regions that do not follow the camera.
inline bool follows_pan(const Buffer& a,const Buffer& b,int w,int h,int x,int y,Shift v) {
    if(!v.filtered) return exact_tile(a,b,w,h,x,y,v);
    const int mx=std::abs(v.x)+std::abs(v.fx),my=std::abs(v.y)+std::abs(v.fy);
    if(x<mx || y<my || x+tile+mx>w || y+tile+my>h) return false;
    const int d=v.y*w+v.x;
    int raw=0,aligned=0,wins=0;
    for(int j=0;j<6;++j) {
        const int p=(y+1+j*4)*w+x+(j*13+3)%21;
        const auto* l=a.data()+p;
        const auto* r=b.data()+p;
        const int unshifted=difference(sample8(l,0,0),sample8(r,0,0));
        const int shifted=difference(sample8(l-d,-v.fx,-v.fy*w,v.quarter_x,v.quarter_y),
                                     sample8(r+d,v.fx,v.fy*w,v.quarter_x,v.quarter_y));
        raw+=unshifted; aligned+=shifted;
        wins+=shifted+6<unshifted;
    }
    return wins>=4 && aligned<6*12*3 && aligned*3+48<raw;
}

#ifdef HEXEN_NEU_TRIAL
} // namespace hexen::midpoint
#include "neu_player_trial.hpp"
namespace hexen::midpoint {
#endif

// An extra half-pixel tap is used only for a supported residual. All
// candidates have a two-pixel halo around BOTH endpoints.
inline void refine(std::vector<Shift>& field, const Buffer& a,const Buffer& b,int w,int h,
                   returnal_fast::ThreadPool& pool, motion::Batch& model) {
    const int cols=(w+tile-1)/tile, rows=(h+tile-1)/tile;
    if(cols*rows>9216) { model.begin(cols*rows); return; }
    const auto pan=pan_hint(a,b,w,h);
    bool compact=pan.x || pan.y || pan.fx || pan.fy;
    auto& indices=model.indices;
    indices.clear();
    field.resize(cols*rows);
    auto eligible=[&](int x,int y,const Shift& v) {
        const int mx=std::abs(v.x)+2,my=std::abs(v.y)+2;
        return x>=mx && y>=my && x+tile+mx<=w && y+tile+my<=h;
    };
    if(compact) {
        // Verify globally proposed shifts per tile. Only unresolved
        // interior tiles need rows in the pointwise motion network.
        const auto start=motion::stamp();
        pool.compose_rows(rows,[&](int,int first,int end) {
            for(int row=first;row<end;++row) for(int col=0;col<cols;++col) {
                const int x=col*tile,y=row*tile;
                auto& v=field[row*cols+col];
                if(follows_pan(a,b,w,h,x,y,pan)) {
                    v=pan;
                    v.exact=true;
                } else v=search(a.data(),b.data(),w,h,x,y);
            }
        });
        int skipped=0;
        for(int k=0;k<cols*rows;++k) {
            const auto& v=field[k];
            if(v.exact) ++skipped;
            else if(eligible(k%cols*tile,k/cols*tile,v)) indices.push_back(k);
        }
        if(pan.filtered) model.filtered_tiles+=skipped;
        else model.pan_tiles+=skipped;
        model.pan_frames+=skipped>0;
        model.pan_search_ms+=motion::stamp()-start;
        if(indices.empty()) { ++model.empty; return; }
    }
    int slots=compact ? int(indices.size()) : cols*rows;
    auto* features=model.begin(slots);
    if(!features) {
        if(!compact) field.clear();
        return;
    }
    auto prepare=[&](int x,int y,Shift& v,uint16_t* dst) {
        auto cost=[&](int dx,int dy) {
            const int offset=(v.y+dy)*w+v.x+dx;
            auto acc=vdupq_n_u16(0);
            for(int r=3;r<tile;r+=6) {
                const int pos=(y+r)*w+x+((r/6)%2?15:4);
                auto l=vreinterpretq_u8_u32(vld1q_u32(a.data()+pos-offset));
                auto t=vreinterpretq_u8_u32(vld1q_u32(b.data()+pos+offset));
                acc=vpadalq_u8(acc,vabdq_u8(l,t));
            }
            return vaddlvq_u16(acc)*(1.f/(48.f*255));
        };
        const float center=cost(0,0);
        if(center<.003f) return;
        // A candidate can never pass final validation if the original
        // disagreement is too small or dominated by a brightness shift.
        // Test that necessary condition before constructing 24 more costs.
        const int p=y*w+x,offset=v.y*w+v.x;
        auto original=vdupq_n_u16(0),before=original,after=original;
        for(int j=0;j<4;++j) {
            const int at=p+(1+j*6)*w+(j%2?4:15);
            const auto l=sample8(a.data()+at-offset,0,0);
            const auto r=sample8(b.data()+at+offset,0,0);
            before=vpadalq_u8(before,l);
            after=vpadalq_u8(after,r);
            original=vpadalq_u8(original,vabdq_u8(l,r));
        }
        const int drift=std::abs(int(vaddlvq_u16(before))-int(vaddlvq_u16(after)));
        const int error=vaddlvq_u16(original);
        if(drift*4>=error*3 || error*9<=96) return;
        v.error=uint16_t(error);
        // Sparse runs of exactly stationary pixels around an otherwise
        // moving tile often mark captions or HUD. Keep the integer
        // result here instead of pulling the boundary into the scene.
        bool fixed=false;
        for(int j=-4;j<tile+4 && !fixed;j+=4) {
            for(int i=-4;i<=tile;i+=8) {
                const int at=(y+j)*w+x+i;
                if(vminvq_u32(vceqq_u32(vld1q_u32(a.data()+at),vld1q_u32(b.data()+at)))) {
                    fixed=true;
                    break;
                }
            }
        }
        if(fixed) return;
        v.candidate=true;
        motion::encode(dst,true,[&](int dx,int dy) {
            return dx || dy ? cost(dx,dy) : center;
        });
    };
    if(compact) {
        const auto start=motion::stamp();
        pool.compose_rows(slots,[&](int,int first,int end) {
            for(int idx=first;idx<end;++idx) {
                const int k=indices[idx];
                prepare(k%cols*tile,k/cols*tile,field[k],features+32*idx);
            }
        });
        model.pan_feature_ms+=motion::stamp()-start;
    } else {
        // Search and encode one strip while its source pixels are hot.
        // Per-strip clocks separate feature work from native search
        // without timing inside a tile or synchronizing between phases.
        std::atomic<uint64_t> search_us{0},feature_us{0};
        pool.compose_rows(rows,[&](int,int first,int end) {
            double matching=0,packing=0;
            for(int row=first;row<end;++row) {
                const double start=motion::stamp();
                const int y=row*tile;
                for(int col=0;col<cols;++col)
                    field[row*cols+col]=search(a.data(),b.data(),w,h,col*tile,y);
                const double split=motion::stamp();
                for(int col=0;col<cols;++col) {
                    int k=row*cols+col;
                    if(eligible(col*tile,y,field[k])) prepare(col*tile,y,field[k],features+32*k);
                }
                matching+=split-start;
                packing+=motion::stamp()-split;
            }
            search_us.fetch_add(uint64_t(matching*1000+.5),std::memory_order_relaxed);
            feature_us.fetch_add(uint64_t(packing*1000+.5),std::memory_order_relaxed);
        });
        model.search_worker_ms+=search_us.load()*.001;
        model.feature_worker_ms+=feature_us.load()*.001;
    }
    int active[512],packed=0;
    for(int idx=0;idx<slots;++idx) {
        if(!field[compact?indices[idx]:idx].candidate) continue;
        if(packed<512) active[packed]=idx;
        ++packed;
    }
    model.packed+=packed;
    if(!packed) { ++model.empty; return; }
    if(slots>512 && packed<=512 && model.select_small(active,packed)) {
        // active[] is increasing, so the old row map can be reduced in place.
        if(!compact) indices.resize(packed);
        for(int i=0;i<packed;++i) indices[i]=compact?indices[active[i]]:active[i];
        indices.resize(packed);
        compact=true;
        slots=packed;
    }
    if(auto* output=model.infer()) {
        const double validate=motion::stamp();
        std::atomic<int> accepted{0};
        auto check=[&](int,int first,int end) {
            int count=0;
            for(int idx=first;idx<end;++idx) {
                const int i=compact?indices[idx]:idx;
                auto& v=field[i];
                float dx,dy;
                if(!v.candidate || !motion::residual(output+4*idx,dx,dy)) continue;
                auto half_step=[](float x){return x>.26f?1:x<-.26f?-1:0;};
                v.fx=half_step(dx);
                v.fy=half_step(dy);
                if(!v.fx && !v.fy) continue;
                // A fractional prediction must improve alignment on held-out
                // rows. This also protects unchanged high-contrast HUD edges.
                const int p=(i/cols*tile)*w+(i%cols)*tile;
                const int offset=v.y*w+v.x;
                auto proposed=vdupq_n_u16(0);
                for(int j=0;j<4;++j) {
                    int at=p+(1+j*6)*w+(j%2?4:15);
                    const auto* left=a.data()+at-offset;
                    const auto* right=b.data()+at+offset;
                    proposed=vpadalq_u8(proposed,vabdq_u8(sample8(left,-v.fx,-v.fy*w),sample8(right,v.fx,v.fy*w)));
                }
                if(int(vaddlvq_u16(proposed))*10+96 >= v.error*9) v.fx=v.fy=0;
                else ++count;
            }
            if(count) accepted.fetch_add(count,std::memory_order_relaxed);
        };
        if(slots<=128) check(0,0,slots);
        else pool.compose_rows(slots,check);
        model.accepted+=accepted.load(std::memory_order_relaxed);
        model.validate_ms+=motion::stamp()-validate;
    }
}

inline float16x8_t sample16(const __fp16* p,int x,int y,bool qx=false,bool qy=false) {
    auto avg=[](float16x8_t a,float16x8_t b) {
        return vaddq_f16(vmulq_n_f16(a,.5f),vmulq_n_f16(b,.5f));
    };
    auto row=[&](const __fp16* q) {
        auto a=vld1q_f16(q);
        if(!x) return a;
        auto b=avg(a,vld1q_f16(q+4*x));
        return qx?avg(a,b):b;
    };
    auto a=row(p);
    if(!y) return a;
    auto b=avg(a,row(p+4*y));
    return qy?avg(a,b):b;
}

// Select the sampling kernel once per tile. The ordinary integer path
// never evaluates subpixel branches inside the NEON pixel loop.
template<bool fractional,int span=tile>
inline void draw_tile(const Buffer& a,const Buffer& b,Pixel* out,int w,int h,int x,int y,
                      const __fp16* prior,const __fp16* current,__fp16* hdr,Shift v) {
    const int fx=fractional?v.fx:0,fy=fractional?v.fy:0;
    const int offset=v.y*w+v.x;
    if(!fractional && !offset) {
        // Both warp choices coincide. No need to read the motion guides
        // or build a disagreement mask for unshifted HDR pixels.
        for(int j=y;j<std::min(h,y+span);++j) {
            const int end=j*w+std::min(w,x+span);
            if(hdr) {
                for(int p=4*(j*w+x);p<4*end;p+=8) {
                    auto l=vld1q_f16(prior+p),r=vld1q_f16(current+p);
                    auto avg=vaddq_f16(vmulq_n_f16(l,.5f),vmulq_n_f16(r,.5f));
                    vst1q_f16(hdr+p,vbslq_f16(vceqq_f16(l,r),l,avg));
                }
            } else {
                for(int i=j*w+x;i<end;i+=4) {
                    auto avg=vrhaddq_u8(sample8(a.data()+i,0,0),sample8(b.data()+i,0,0));
                    vst1q_u32(out+i,vreinterpretq_u32_u8(avg));
                }
            }
        }
        return;
    }
    for(int j=y;j<std::min(h,y+span);++j) for(int i=j*w+x;i<j*w+std::min(w,x+span);i+=4) {
        auto left=vld1q_u32(a.data()+i), right=vld1q_u32(b.data()+i);
        auto l=sample8(a.data()+i-offset,-fx,-fy*w,v.quarter_x,v.quarter_y);
        auto r=sample8(b.data()+i+offset,fx,fy*w,v.quarter_x,v.quarter_y);
        auto result=vreinterpretq_u32_u8(vrhaddq_u8(l,r));
        auto left8=vreinterpretq_u8_u32(left), right8=vreinterpretq_u8_u32(right);
        auto disagreement=[](uint8x16_t p,uint8x16_t q) {
            return vpaddlq_u16(vpaddlq_u8(vabdq_u8(p,q)));
        };
        // A tile can straddle moving scenery and stationary HUD.
        // Use the unwarped pair where the shift makes local agreement worse.
        auto raw=disagreement(left8,right8);
        auto fallback=vorrq_u32(vcleq_u32(raw,vdupq_n_u32(6)),
            vcgtq_u32(disagreement(l,r),vaddq_u32(raw,vdupq_n_u32(12))));
        auto blend=vreinterpretq_u32_u8(vrhaddq_u8(left8,right8));
        if (!hdr) {
            vst1q_u32(out+i,vbslq_u32(fallback,blend,result));
            continue;
        }
        // Match on compact guides, blend actual scRGB. Preserve negative
        // channels, highlight headroom and exact stationary pixels.
        auto masks=vzipq_u32(fallback,fallback);
        for(int k=0;k<2;k++) {
            const auto select=vreinterpretq_u16_u32(masks.val[k]);
            int p=(i+k*2)*4;
            auto u=vbslq_f16(select,vld1q_f16(prior+p),sample16(prior+p-4*offset,-fx,-fy*w,v.quarter_x,v.quarter_y));
            auto right_hdr=vbslq_f16(select,vld1q_f16(current+p),sample16(current+p+4*offset,fx,fy*w,v.quarter_x,v.quarter_y));
            auto avg=vaddq_f16(vmulq_n_f16(u,.5f),vmulq_n_f16(right_hdr,.5f));
            vst1q_f16(hdr+p,vbslq_f16(vceqq_f16(u,right_hdr),u,avg));
        }
    }
}

struct MotionStats {
    uint64_t checked=0,rolls=0,tiles=0;
};

inline bool midpoint(const Buffer& a,const Buffer& b,Pixel* out,int w,int h,returnal_fast::ThreadPool& pool,
                     const __fp16* prior=nullptr,const __fp16* current=nullptr,__fp16* hdr=nullptr,
                     motion::Batch* network=nullptr,std::vector<Shift>* scratch=nullptr,MotionStats* stats=nullptr) {
    if(w<tile || h<tile || w%4 || a.size()!=size_t(w)*h || b.size()!=a.size()) return false;
    // Reject a widespread mismatch. Caller repeats the previous frame on cuts.
    int changed=0,n=0;
    for(int y=4;y<h;y+=8) for(int x=4;x<w;x+=8) {
        const auto p=a[y*w+x],q=b[y*w+x];
        int error=0;
        for(int k : {0,8,16}) error+=std::abs(int((p>>k)&255)-int((q>>k)&255));
        changed+=error>96;
        ++n;
    }
    if(changed*2>n) return false;
    if(scratch) scratch->clear();
    if(network && scratch) refine(*scratch,a,b,w,h,pool,*network);
    const bool field=scratch && !scratch->empty();
    const Shift pan=field ? Shift{} : pan_hint(a,b,w,h);
    const bool check=!(pan.x || pan.y || pan.fx || pan.fy);
    const float roll=check ? roll_hint(a,b,w,h) : 0.f;
    const float sine=std::sin(roll*.5f);
#ifdef HEXEN_NEU_TRIAL
    auto* learned=trial;
    if(learned && !roll) learned->infer(a,b,w,h);
#endif
    std::atomic<int> supported{0};
    if(stats) { stats->checked+=check; stats->rolls+=roll!=0; }
    pool.compose_rows((h+tile-1)/tile,[&](int,int begin,int end) {
        int count=0;
        for(int y=begin*tile;y<end*tile;y+=tile) for(int x=0;x<w;x+=tile) {
            if(roll) {
                // Validate small blocks independently. One partial tile on
                // an edge should not discard a full row of camera motion.
                Shift fallback;
                bool searched=false, used=false;
                for(int j=y;j<std::min(h,y+tile);j+=8) for(int i=x;i<std::min(w,x+tile);i+=8) {
                    auto v=rotation_shift(sine,w,h,i+4,j+4);
                    const int mx=std::abs(v.x)+std::abs(v.fx),my=std::abs(v.y)+std::abs(v.fy);
                    int raw=0,fit=0;
                    if(i>=mx && i+8+mx<=w && j>=my && j+8+my<=h) {
                        for(int k : {1,4,6}) {
                            int at=(j+k)*w+i+(k%5);
                            const auto l=a.data()+at,r=b.data()+at;
                            int d=v.y*w+v.x;
                            raw+=difference(sample8(l,0,0),sample8(r,0,0));
                            fit+=difference(sample8(l-d,-v.fx,-v.fy*w,v.quarter_x,v.quarter_y),
                                            sample8(r+d,v.fx,v.fy*w,v.quarter_x,v.quarter_y));
                        }
                    }
                    if(fit+24<raw && fit<360) used=true;
                    else {
                        if(!searched) {
                            fallback=field ? (*scratch)[y/tile*((w+tile-1)/tile)+x/tile] :
                                search(a.data(),b.data(),w,h,x,y);
                            searched=true;
                        }
                        v=fallback;
                    }
                    draw_tile<true,8>(a,b,out,w,h,i,j,prior,current,hdr,v);
                }
                count+=used;
                continue;
            }
            const auto v=field ? (*scratch)[y/tile*((w+tile-1)/tile)+x/tile] :
                follows_pan(a,b,w,h,x,y,pan) ? pan :
#ifdef HEXEN_NEU_TRIAL
                learned ? learned->propose(a,b,w,h,x,y) :
#endif
                search(a.data(),b.data(),w,h,x,y);
            if(v.fx || v.fy) draw_tile<true>(a,b,out,w,h,x,y,prior,current,hdr,v);
            else draw_tile<false>(a,b,out,w,h,x,y,prior,current,hdr,v);
        }
        if(count) supported.fetch_add(count,std::memory_order_relaxed);
    });
    if(stats) stats->tiles+=supported.load();
    return true;
}

// The user can opt in independently of the lower-rate Async effect predictor.
// One previous finished Sync frame. No unbounded history or lookahead queue.
struct History {
    MotionStats stats;
    motion::Batch* network=nullptr;
    std::vector<Shift> scratch;
    Buffer previous, guide;
    std::vector<uint8_t> prior_hdr, output;
    double at=0;
    uint64_t generation=0;
    int width=0, height=0;
    bool floating=false;
    void reset() { at=0; }
    bool make(std::vector<uint8_t>& pixels, int w,int h,bool fp16,float inv_white,
              uint64_t gen,double stamp,returnal_fast::ThreadPool& pool,double& gap,bool consume=false) {
        const size_t count=size_t(w)*h;
        if(w<tile || h<tile || w%4 || pixels.size()<count*(fp16?8:4)) { reset(); return false; }
        gap=stamp-at;
        const bool pair=at>0 && gen==generation && w==width && h==height && fp16==floating &&
                        gap>=10 && gap<=100;
        guide.resize(count);
        auto src=reinterpret_cast<const __fp16*>(pixels.data());
        if(fp16) {
            pool.compose_rows(h,[&](int,int first,int last) {
                auto dst=reinterpret_cast<uint8_t*>(guide.data());
                for(int i=first*w*4;i<last*w*4;i+=8) {
                    auto scaled=vmulq_n_f16(vld1q_f16(src+i),__fp16(255.f*inv_white));
                    vst1_u8(dst+i,vqmovn_u16(vcvtq_u16_f16(scaled)));
                }
            });
        } else std::memcpy(guide.data(),pixels.data(),count*4);
        bool made=false;
        if(pair) {
            // UpdateSubresource reads both padding rows as well.
            output.resize(size_t(w)*(h+2)*(fp16?8:4));
            std::memset(output.data()+count*(fp16?8:4),0,size_t(w)*2*(fp16?8:4));
            made=midpoint(previous,guide,reinterpret_cast<Pixel*>(output.data()),w,h,pool,
                          reinterpret_cast<const __fp16*>(prior_hdr.data()),src,
                          fp16 ? reinterpret_cast<__fp16*>(output.data()) : nullptr,network,&scratch,&stats);
        }
        previous.swap(guide);
        if(fp16) {
            if(consume) prior_hdr.swap(pixels);
            else prior_hdr.assign(pixels.begin(),pixels.begin()+count*8);
        }
        generation=gen; width=w; height=h; floating=fp16; at=stamp;
        return made;
    }
};
} // namespace hexen::midpoint
