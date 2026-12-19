#pragma once
#include <algorithm>
#include <arm_neon.h>
#include <chrono>
#include <vector>
#include <cmath>
#include <cstdint>

// Features and output scale are shared by both motion paths and the local
// trainer. One row per tile. The caller always owns a usable CPU estimate.
namespace hexen::motion {
struct DeadlineBackoff {
    int late=0, remaining=0;
    double last=0;
    uint64_t skipped=0;
    void observe(bool on_time,double now) {
        if(on_time || now-last>250 || now<last) late=remaining=0;
        last=now;
        if(on_time) return;
        late=std::min(late+1,3);
        remaining=late-1;
    }
    bool allow(double now) {
        if(now-last>250 || now<last) late=remaining=0;
        if(!remaining) return true;
        --remaining;
        ++skipped;
        return false;
    }
};

struct Batch {
    DeadlineBackoff backoff;
    virtual ~Batch()=default;
    virtual uint16_t* begin(int count)=0;
    virtual const uint16_t* infer()=0;
    // Scores come only from source pixels. Keep a stable raster-order map
    // into the small pointwise graph, even for a field larger than 9216.
    static constexpr int limit=512;
    uint64_t examined=0, eligible=0, overflow=0;
    template<class Score> int choose(int count,Score score) {
        indices.clear();
        examined+=count;
        for(int k=0;k<count;++k) if(score(k)>0) indices.push_back(k);
        eligible+=indices.size();
        if(indices.size()>limit) {
            overflow+=indices.size()-limit;
            std::nth_element(indices.begin(),indices.begin()+limit,indices.end(),[&](int a,int b){
                return score(a)>score(b) || (score(a)==score(b) && a<b);
            });
            indices.resize(limit);
            std::sort(indices.begin(),indices.end());
        }
        if(indices.empty()) ++empty;
        return int(indices.size());
    }
    // Only the display thread owns the counters and compact row map.
    uint64_t accepted=0, pan_tiles=0, filtered_tiles=0, pan_frames=0, packed=0, empty=0;
    double pan_search_ms=0, pan_feature_ms=0, validate_ms=0;
    double search_worker_ms=0, feature_worker_ms=0;
    std::vector<int> indices;
    uint64_t small_batches=0;
};

inline double stamp() {
    return std::chrono::duration<double,std::milli>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

template<class Cost>
inline void encode(uint16_t* dst,bool symmetric,Cost cost) {
    float cells[25],lo=1.e9f,hi=0;
    for(int j=-2;j<=2;++j) for(int i=-2;i<=2;++i) {
        const float value=cost(i,j);
        if(!std::isfinite(value)) { std::fill_n(dst,32,0); return; }
        cells[(j+2)*5+i+2]=value;
        lo=std::min(lo,value);
        hi=std::max(hi,value);
    }
    const float scale=32768.f/std::max(.01f,hi-lo);
    const auto minimum=vdupq_n_f32(lo),half=vdupq_n_f32(.5f);
    for(int i=0;i<24;i+=4) {
        auto values=vsubq_f32(vld1q_f32(cells+i),minimum);
        vst1_u16(dst+i,vmovn_u32(vcvtq_u32_f32(vfmaq_n_f32(half,values,scale))));
    }
    dst[24]=uint16_t((cells[24]-lo)*scale+.5f);
    auto encode_scalar=[](float x) { return uint16_t(std::clamp(x,0.f,1.f)*32768.f+.5f); };
    dst[25]=encode_scalar(lo*8);
    dst[26]=encode_scalar(hi*4);
    dst[27]=encode_scalar(cells[12]*8);
    dst[28]=symmetric?32768:0;
    std::fill_n(dst+29,3,0);
}

inline bool residual(const uint16_t* output,float& x,float& y) {
    // Two independently trained targets: patch support and support for
    // nonzero residual motion. Reject uncertainty rather than shifting text.
    const auto value=[&](int i) { return (int(output[i])-32768)/8192.f; };
    if(value(2)<.65f || value(3)<.38f) return false;
    x=value(0); y=value(1);
    return std::abs(x)<=1.25f && std::abs(y)<=1.25f && x*x+y*y>.0225f;
}
} // namespace hexen::motion
