#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <d3d11on12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "json.hpp"
#include "correction_cadence.hpp"
#include "gpu_readback.hpp"
#define HEXEN_HDR_WIN32_QUERY 1
#include "hdr_pipeline.hpp"
#include "universal_teacher_engine.hpp"
#include "hybrid_shader.hpp"
#include "effect_cadence.hpp"
#include "submission_window.hpp"

using Microsoft::WRL::ComPtr;
using Json = nlohmann::json;

static void hr_check(HRESULT hr, const char* op) {
    if (FAILED(hr)) {
        std::ostringstream os;
        os << op << " failed (0x" << std::hex << unsigned(hr) << ")";
        throw std::runtime_error(os.str());
    }
}

#define HEXEN_DX12_REPLAY
#include "dx12_hybrid.hpp"

namespace {

static uint64_t qpc_now() {
    LARGE_INTEGER v{};
    QueryPerformanceCounter(&v);
    return uint64_t(v.QuadPart);
}

static uint64_t qpc_hz() {
    static const uint64_t hz = []() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return uint64_t(f.QuadPart);
    }();
    return hz;
}

struct Stats {
    int n = 0;
    double mean = 0, p50 = 0, p95 = 0, worst = 0;
};

static Stats summarize(std::vector<double> v) {
    if (v.empty()) return {};
    std::sort(v.begin(), v.end());
    double sum = 0;
    for (double x : v) sum += x;
    auto pct = [&](int p) {
        size_t idx = (size_t(p) * v.size() + 99) / 100;
        if (idx == 0) idx = 1;
        return v[std::min(idx - 1, v.size() - 1)];
    };
    return {int(v.size()), sum / v.size(), pct(50), pct(95), v.back()};
}

static Json stats_json(const Stats& s) {
    return {{"n", s.n}, {"mean", s.mean}, {"p50", s.p50}, {"p95", s.p95}, {"max", s.worst}};
}

static std::string replace_once(const std::string& src, const std::string& old_sub, const std::string& new_sub,
                                const char* tag) {
    size_t pos = src.find(old_sub);
    if (pos == std::string::npos) throw std::runtime_error(std::string("Shader anchor missing: ") + tag);
    std::string out = src;
    out.replace(pos, old_sub.size(), new_sub);
    return out;
}

static std::string build_shader_source(const std::string& arm) {
    std::string src(hexen::gpu::shaders, sizeof(hexen::gpu::shaders) - 1);
    if (arm == "min16float") {
        const std::string old_fn = R"lab(float3 invCurve(float3 p) { return p*p*(.758+.242*p); }

// Identical configured grid for the outputs. 'prepared' applies the
// constant gain once on Oryon. In the raw variant the shader owns gain.
float4 reconstruct(int2 p) {
    float3 base=image.Load(int3(p+origin,0)).rgb;
#ifdef HEXEN_LIVE
    if(splitMode>=1 && splitMode<=4 && splitX>0 && splitX<outputSize.x) {
        if(p.x==splitX-1)
            return hdrMode ? float4(float3(.007,.009,.015)*white,1)
                           : float4(20./255.,24./255.,32./255.,1);
        if(p.x==splitX)
            return hdrMode ? float4(float3(.085,.700,1.)*white,1)
                           : float4(82./255.,218./255.,1.,1);
        if(p.x<splitX) return float4(base,1);
    }
#endif
    float3 nativeP=hdrMode ? percept(base) : base;
    int2 grid=grid2;
    int2 fit=min(grid,(sourceSize*grid.yx+sourceSize.yx/2)/sourceSize.yx);
    float2 coord=(grid-fit)/2+(p+.5)*(float2(fit)/sourceSize)-.5;
#ifdef HEXEN_LIVE
    int2 cell=clamp(int2(floor(coord+.5)),0,grid-1);
    coord-=displacement;
    if(regional & 4) coord-=residualFlow.Load(int3(cell/16,0)).xy;
    if(any(coord<-.5) || any(coord>grid-.5)) return float4(base,1);
#endif
    coord=clamp(coord,0,grid-1);
    int2 start=int2(coord);
    float2 fracXY=coord-start;
    float total=0,best=0;
    float3 sum=0;
#ifdef HEXEN_LIVE
    float3 now=currentProxy.Load(int3(cell+int2(0,grid1.y),0)).rgb;
    float mismatch=3;
    float visible=0;
#endif
    [unroll] for (int k=0;k<4;k++) {
        int2 q=int2(k%2,k/2);
        int3 uv=int3(min(start+q,grid-1),0);
        float4 saved=guides.Load(uv);
        float3 diff=(nativeP-saved.rgb)*7.416198487;
        float lden=1+0.9*max(0,max(max(max(nativeP.x,nativeP.y),nativeP.z),max(max(saved.x,saved.y),saved.z))-0.25);
        float lden2=lden*lden;
        float range=lden2/(lden2+dot(diff,diff));
        float2 spatial=lerp(1-fracXY,fracXY,float2(q));
#ifdef HEXEN_LIVE
        // Rejected taps must have no influence on range, hue or normalization.
        if((regional & 1) && saved.a<.5) continue;
        mismatch=min(mismatch,dot(abs(now-saved.rgb),float3(1,1,1)));
        visible+=saved.a*spatial.x*spatial.y;
#endif
        float wt=spatial.x*spatial.y*range;
        sum+=edits.Load(uv).rgb*wt;
        best=max(best,range);
        total+=wt;
    }
#ifdef HEXEN_LIVE
    if(total<=0) return float4(base,1);
    float conf=saturate(3.5*total)*(lockMode==2?best*best:lockMode?best:1);
    if(regional & 1) {
        // Validate on the actual image even when CPU alignment came from
        // the preceding proxy. At a fine edge allow either side to match.
        conf*=smoothstep(.5,1,visible)*(1-smoothstep(.28,.50,mismatch));
    }
    float3 delta=sum*editGain*ageWeight/(total+1e-6);
#else
    float conf=saturate(3.5*total)*best;
    float3 delta=sum*(reserved?1:1.35)/(total+1e-6);
#endif
    float lum=dot(delta,float3(.25,.5,.25));
#ifdef HEXEN_LIVE
    delta=lerp(lum.xxx,delta,lockMode?conf:1)*conf;
#else
    delta=lerp(lum.xxx,delta,conf)*conf;
#endif
    float peak=hdrMode ? clamp(max(max(base.x,base.y),base.z)/white,0,512)
                       : max(max(base.x,base.y),base.z);
    float3 relit;
    if(hdrMode) {
        float gain=peak<=1?1:min(2,sqrt(peak))/(1+.35*(peak-1));
        relit=max(min(0,base),base+white*gain*(invCurve(max(0,nativeP+delta))-invCurve(nativeP)));
    } else {
        relit=saturate(base+delta);
    }
#ifdef HEXEN_LIVE
    // Same bright/neutral text roll-off as OverlayPostView's HDR/SDR paths,
    // gated by 5-cell local contrast on the current small picture so clouds, snow and walls stay lit.
    if(regional & 2) {
        float protect=0;
        float hudNeutral=0;
        if(hdrMode) {
            if(peak>.60) {
                float mn=max(0,min(min(base.x,base.y),base.z)/white);
                hudNeutral=saturate((.25-max(0,peak-mn))/.20);
                protect=max(hudNeutral*saturate((peak-.60)/.35),saturate((peak-.85)/.15));
            }
        } else if(peak>205./255.) {
            float mn=min(min(base.x,base.y),base.z);
            float wb=saturate((peak-205./255.)*(255./42.));
            hudNeutral=saturate((48./255.-(peak-mn))*(255./36.));
            float wp=saturate((peak-238./255.)*(255./17.));
            protect=max(wb*hudNeutral,wp);
        }
        [branch] if(protect>0 && !(regional & 32)) {
            int2 hstep=max(int2(2,2),(14*fit+sourceSize/2)/sourceSize);
            int2 dstep=max(int2(2,2),(10*fit+sourceSize/2)/sourceSize);
            int hyOff=(viewPad.x&1)?0:grid1.y;
            float3 hcL=currentProxy.Load(int3(int2(max(0,cell.x-hstep.x),cell.y+hyOff),0)).rgb;
            float3 hcR=currentProxy.Load(int3(int2(min(grid.x-1,cell.x+hstep.x),cell.y+hyOff),0)).rgb;
            float3 hcU=currentProxy.Load(int3(int2(cell.x,max(0,cell.y-hstep.y)+hyOff),0)).rgb;
            float3 hcD=currentProxy.Load(int3(int2(cell.x,min(grid.y-1,cell.y+hstep.y)+hyOff),0)).rgb;
            float pL=max(max(hcL.x,hcL.y),hcL.z);
            float pR=max(max(hcR.x,hcR.y),hcR.z);
            float pU=max(max(hcU.x,hcU.y),hcU.z);
            float pD=max(max(hcD.x,hcD.y),hcD.z);
            float low=min(max(pL,pR),max(pU,pD));
            float minAx=min(min(pL,pR),min(pU,pD));
            float p01=hdrMode ? max(max(nativeP.x,nativeP.y),nativeP.z) : peak;
            float pLin=hdrMode ? (p01*p01*(.758+.242*p01)) : p01;
            float axDiff=pLin-(hdrMode ? (low*low*(.758+.242*low)) : low);
            float minDiff=pLin-(hdrMode ? (minAx*minAx*(.758+.242*minAx)) : minAx);
            [branch] if(minDiff>.05 && axDiff<.16) {
                float3 hcUL=currentProxy.Load(int3(int2(max(0,cell.x-dstep.x),max(0,cell.y-dstep.y)+hyOff),0)).rgb;
                float3 hcDR=currentProxy.Load(int3(int2(min(grid.x-1,cell.x+dstep.x),min(grid.y-1,cell.y+dstep.y)+hyOff),0)).rgb;
                float3 hcUR=currentProxy.Load(int3(int2(min(grid.x-1,cell.x+dstep.x),max(0,cell.y-dstep.y)+hyOff),0)).rgb;
                float3 hcDL=currentProxy.Load(int3(int2(max(0,cell.x-dstep.x),min(grid.y-1,cell.y+dstep.y)+hyOff),0)).rgb;
                float3 hcL1=currentProxy.Load(int3(int2(max(0,cell.x-1),cell.y+hyOff),0)).rgb;
                float3 hcR1=currentProxy.Load(int3(int2(min(grid.x-1,cell.x+1),cell.y+hyOff),0)).rgb;
                float3 hcU1=currentProxy.Load(int3(int2(cell.x,max(0,cell.y-1)+hyOff),0)).rgb;
                float3 hcD1=currentProxy.Load(int3(int2(cell.x,min(grid.y-1,cell.y+1)+hyOff),0)).rgb;
                float pUL=max(max(hcUL.x,hcUL.y),hcUL.z);
                float pDR=max(max(hcDR.x,hcDR.y),hcDR.z);
                float pUR=max(max(hcUR.x,hcUR.y),hcUR.z);
                float pDL=max(max(hcDL.x,hcDL.y),hcDL.z);
                float pL1=max(max(hcL1.x,hcL1.y),hcL1.z);
                float pR1=max(max(hcR1.x,hcR1.y),hcR1.z);
                float pU1=max(max(hcU1.x,hcU1.y),hcU1.z);
                float pD1=max(max(hcD1.x,hcD1.y),hcD1.z);
                float lowDg=min(max(pUL,pDR),max(pUR,pDL));
                float low1=min(max(pL1,pR1),max(pU1,pD1));
                low=min(low,min(lowDg,low1));
            }
            float hdiff=pLin-(hdrMode ? (low*low*(.758+.242*low)) : low);
            protect*=saturate((hdiff-.06)/.10);
        }
        if(protect>0) relit=lerp(relit,base,.88*protect);
    }
#endif
    return action==7 ? float4(relit,1) : float4(relit-base,0);
})lab";

        const std::string new_fn = R"lab(float3 invCurve(float3 p) { return p*p*(.758+.242*p); }
min16float3 invCurve16(min16float3 p) { return p*p*(min16float(.758)+min16float(.242)*p); }

float4 reconstruct(int2 p) {
    float3 base=image.Load(int3(p+origin,0)).rgb;
    min16float3 base16=min16float3(base);
    min16float3 nativeP=min16float3(percept(base));
    int2 grid=grid2;
    int2 fit=min(grid,(sourceSize*grid.yx+sourceSize.yx/2)/sourceSize.yx);
    float2 coord=(grid-fit)/2+(p+.5)*(float2(fit)/sourceSize)-.5;
#ifdef HEXEN_LIVE
    int2 cell=clamp(int2(floor(coord+.5)),0,grid-1);
    coord-=displacement;
    if(regional & 4) coord-=residualFlow.Load(int3(cell/16,0)).xy;
    if(any(coord<-.5) || any(coord>grid-.5)) return float4(base,1);
#endif
    coord=clamp(coord,0,grid-1);
    int2 start=int2(coord);
    float2 fracXY=coord-start;
    float total=0;
    min16float best=0;
    min16float3 sum=0;
#ifdef HEXEN_LIVE
    min16float3 now=min16float3(currentProxy.Load(int3(cell+int2(0,grid1.y),0)).rgb);
    min16float mismatch=3;
    min16float visible=0;
#endif
    [unroll] for (int k=0;k<4;k++) {
        int2 q=int2(k%2,k/2);
        int3 uv=int3(min(start+q,grid-1),0);
        min16float4 saved=min16float4(guides.Load(uv));
        min16float3 diff=(nativeP-saved.rgb)*min16float(7.416198487);
        min16float pmax=max(max(max(nativeP.x,nativeP.y),nativeP.z),max(max(saved.x,saved.y),saved.z));
        min16float lden=min16float(1)+min16float(0.9)*max(min16float(0),pmax-min16float(0.25));
        min16float lden2=lden*lden;
        min16float range=lden2/(lden2+dot(diff,diff));
        float2 spatial=lerp(1-fracXY,fracXY,float2(q));
        float sp=spatial.x*spatial.y;
#ifdef HEXEN_LIVE
        if((regional & 1) && saved.a<min16float(.5)) continue;
        mismatch=min(mismatch,dot(abs(now-saved.rgb),min16float3(1,1,1)));
        visible+=saved.a*min16float(sp);
#endif
        float wt=sp*float(range);
        sum+=min16float3(edits.Load(uv).rgb)*min16float(wt);
        best=max(best,range);
        total+=wt;
    }
#ifdef HEXEN_LIVE
    if(total<=0) return float4(base,1);
    min16float conf=saturate(min16float(3.5)*min16float(total))*(lockMode==2?best*best:lockMode?best:min16float(1));
    if(regional & 1) {
        conf*=smoothstep(min16float(.5),min16float(1),visible)*(min16float(1)-smoothstep(min16float(.28),min16float(.50),mismatch));
    }
    min16float3 delta=sum*min16float(editGain*ageWeight/(total+1e-6));
#else
    min16float conf=saturate(min16float(3.5)*min16float(total))*best;
    min16float3 delta=sum*min16float((reserved?1:1.35)/(total+1e-6));
#endif
    min16float lum=dot(delta,min16float3(.25,.5,.25));
#ifdef HEXEN_LIVE
    delta=lerp(lum.xxx,delta,lockMode?conf:min16float(1))*conf;
#else
    delta=lerp(lum.xxx,delta,conf)*conf;
#endif
    min16float white16=min16float(white);
    min16float peak=clamp(max(max(base16.x,base16.y),base16.z)/white16,min16float(0),min16float(512));
    min16float gain=peak<=min16float(1)?min16float(1):min(min16float(2),sqrt(peak))/(min16float(1)+min16float(.35)*(peak-min16float(1)));
    min16float3 dlin=white16*gain*(invCurve16(max(min16float3(0,0,0),nativeP+delta))-invCurve16(nativeP));
    float3 relit=max(min(0,base),base+float3(dlin));
#ifdef HEXEN_LIVE
    if(regional & 2) {
        min16float protect=min16float(0);
        min16float hudNeutral=min16float(0);
        if(peak>min16float(.60)) {
            min16float mn=max(min16float(0),min(min(base16.x,base16.y),base16.z)/white16);
            hudNeutral=saturate((min16float(.25)-max(min16float(0),peak-mn))/min16float(.20));
            protect=max(hudNeutral*saturate((peak-min16float(.60))/min16float(.35)),saturate((peak-min16float(.85))/min16float(.15)));
        }
        [branch] if(protect>min16float(0) && !(regional & 32)) {
            int2 hstep=max(int2(2,2),(14*fit+sourceSize/2)/sourceSize);
            int2 dstep=max(int2(2,2),(10*fit+sourceSize/2)/sourceSize);
            int hyOff=(viewPad.x&1)?0:grid1.y;
            min16float3 hcL=min16float3(currentProxy.Load(int3(int2(max(0,cell.x-hstep.x),cell.y+hyOff),0)).rgb);
            min16float3 hcR=min16float3(currentProxy.Load(int3(int2(min(grid.x-1,cell.x+hstep.x),cell.y+hyOff),0)).rgb);
            min16float3 hcU=min16float3(currentProxy.Load(int3(int2(cell.x,max(0,cell.y-hstep.y)+hyOff),0)).rgb);
            min16float3 hcD=min16float3(currentProxy.Load(int3(int2(cell.x,min(grid.y-1,cell.y+hstep.y)+hyOff),0)).rgb);
            float pL=float(max(max(hcL.x,hcL.y),hcL.z));
            float pR=float(max(max(hcR.x,hcR.y),hcR.z));
            float pU=float(max(max(hcU.x,hcU.y),hcU.z));
            float pD=float(max(max(hcD.x,hcD.y),hcD.z));
            float low=min(max(pL,pR),max(pU,pD));
            float minAx=min(min(pL,pR),min(pU,pD));
            float p01=float(max(max(nativeP.x,nativeP.y),nativeP.z));
            float pLin=p01*p01*(.758+.242*p01);
            float axDiff=pLin-low*low*(.758+.242*low);
            float minDiff=pLin-minAx*minAx*(.758+.242*minAx);
            [branch] if(minDiff>.05 && axDiff<.16) {
                min16float3 hcUL=min16float3(currentProxy.Load(int3(int2(max(0,cell.x-dstep.x),max(0,cell.y-dstep.y)+hyOff),0)).rgb);
                min16float3 hcDR=min16float3(currentProxy.Load(int3(int2(min(grid.x-1,cell.x+dstep.x),min(grid.y-1,cell.y+dstep.y)+hyOff),0)).rgb);
                min16float3 hcUR=min16float3(currentProxy.Load(int3(int2(min(grid.x-1,cell.x+dstep.x),max(0,cell.y-dstep.y)+hyOff),0)).rgb);
                min16float3 hcDL=min16float3(currentProxy.Load(int3(int2(max(0,cell.x-dstep.x),min(grid.y-1,cell.y+dstep.y)+hyOff),0)).rgb);
                min16float3 hcL1=min16float3(currentProxy.Load(int3(int2(max(0,cell.x-1),cell.y+hyOff),0)).rgb);
                min16float3 hcR1=min16float3(currentProxy.Load(int3(int2(min(grid.x-1,cell.x+1),cell.y+hyOff),0)).rgb);
                min16float3 hcU1=min16float3(currentProxy.Load(int3(int2(cell.x,max(0,cell.y-1)+hyOff),0)).rgb);
                min16float3 hcD1=min16float3(currentProxy.Load(int3(int2(cell.x,min(grid.y-1,cell.y+1)+hyOff),0)).rgb);
                float pUL=float(max(max(hcUL.x,hcUL.y),hcUL.z));
                float pDR=float(max(max(hcDR.x,hcDR.y),hcDR.z));
                float pUR=float(max(max(hcUR.x,hcUR.y),hcUR.z));
                float pDL=float(max(max(hcDL.x,hcDL.y),hcDL.z));
                float pL1=float(max(max(hcL1.x,hcL1.y),hcL1.z));
                float pR1=float(max(max(hcR1.x,hcR1.y),hcR1.z));
                float pU1=float(max(max(hcU1.x,hcU1.y),hcU1.z));
                float pD1=float(max(max(hcD1.x,hcD1.y),hcD1.z));
                float lowDg=min(max(pUL,pDR),max(pUR,pDL));
                float low1=min(max(pL1,pR1),max(pU1,pD1));
                low=min(low,min(lowDg,low1));
            }
            float hdiff=pLin-low*low*(.758+.242*low);
            protect*=min16float(saturate((hdiff-.06)/.10));
        }
        if(protect>min16float(0)) relit=lerp(relit,base,.88*float(protect));
    }
#endif
    return action==7 ? float4(relit,1) : float4(relit-base,0);
})lab";
        return replace_once(src, old_fn, new_fn, "reconstruct");
    }

    if (arm == "refine_hoist" || arm == "refine_coarse_fine") {
        const std::string old_ref = R"lab(float4 refineMotion(int2 tile) {
    int2 center=min(tile*16+8,grid2-7);
    int2 prior=int2(round(displacement));
    float best=1e5, runner=1e5, initial=0;
    int2 chosen=0;
    [loop] for(int i=-1;i<81;i++) {
        int2 d=i<0 ? int2(0,0) : int2(i%9-4,i/9-4);
        if(i==40) continue;
        float cost=0;
        [unroll] for(int j=0;j<9;j++) {
            int2 p=clamp(center+int2(j%3-1,j/3-1)*6,0,grid2-1);
            float3 now=currentProxy.Load(int3(p+int2(0,grid1.y),0)).rgb;
            float4 ref=guides.Load(int3(p-prior-d,0));
            float err=dot(abs(now-ref.rgb),float3(1,1,1));
            cost+=ref.a>.5 ? min(.25,err) : .25;
        }
        if(i<0) {
            initial=cost;
            if(cost<.05) return 0;
        }
        cost+=.012*dot(abs(float2(d)),float2(1,1));
        if(cost<best) {runner=best; best=cost; chosen=d;}
        else runner=min(runner,cost);
    }
    // Ambiguity, occlusions and cuts never authorize a new displacement.
    if(best>=.77*initial || best>.82 || runner-best<.020) return 0;
    return float4(float2(prior+chosen)-displacement,0,0);
})lab";

        const std::string hoist_ref = R"lab(float4 refineMotion(int2 tile) {
    int2 center=min(tile*16+8,grid2-7);
    int2 prior=int2(round(displacement));
    float3 now[9];
    [unroll] for(int j=0;j<9;j++) {
        int2 p=clamp(center+int2(j%3-1,j/3-1)*6,0,grid2-1);
        now[j]=currentProxy.Load(int3(p+int2(0,grid1.y),0)).rgb;
    }
    float best=1e5, runner=1e5, initial=0;
    int2 chosen=0;
    [loop] for(int i=-1;i<81;i++) {
        int2 d=i<0 ? int2(0,0) : int2(i%9-4,i/9-4);
        if(i==40) continue;
        float cost=0;
        [unroll] for(int j=0;j<9;j++) {
            int2 p=clamp(center+int2(j%3-1,j/3-1)*6,0,grid2-1);
            float4 ref=guides.Load(int3(p-prior-d,0));
            float err=dot(abs(now[j]-ref.rgb),float3(1,1,1));
            cost+=ref.a>.5 ? min(.25,err) : .25;
        }
        if(i<0) {
            initial=cost;
            if(cost<.05) return 0;
        }
        cost+=.012*dot(abs(float2(d)),float2(1,1));
        if(cost<best) {runner=best; best=cost; chosen=d;}
        else runner=min(runner,cost);
    }
    if(best>=.77*initial || best>.82 || runner-best<.020) return 0;
    return float4(float2(prior+chosen)-displacement,0,0);
})lab";

        const std::string coarse_fine_ref = R"lab(float4 refineMotion(int2 tile) {
    int2 center=min(tile*16+8,grid2-7);
    int2 prior=int2(round(displacement));
    float3 now[9];
    [unroll] for(int j=0;j<9;j++) {
        int2 p=clamp(center+int2(j%3-1,j/3-1)*6,0,grid2-1);
        now[j]=currentProxy.Load(int3(p+int2(0,grid1.y),0)).rgb;
    }
    float best=1e5, runner=1e5, initial=0;
    int2 chosen=0;
    [loop] for(int c=0;c<25;c++) {
        int2 d=c==0 ? int2(0,0) : int2(((c-1)%5)*2-4,((c-1)/5)*2-4);
        if(c>0 && d.x==0 && d.y==0) d=int2(-4,-4);
        float cost=0;
        [unroll] for(int j=0;j<9;j++) {
            int2 p=clamp(center+int2(j%3-1,j/3-1)*6,0,grid2-1);
            float4 ref=guides.Load(int3(p-prior-d,0));
            float err=dot(abs(now[j]-ref.rgb),float3(1,1,1));
            cost+=ref.a>.5 ? min(.25,err) : .25;
        }
        if(c==0) {
            initial=cost;
            if(cost<.05) return 0;
        }
        cost+=.012*dot(abs(float2(d)),float2(1,1));
        if(cost<best) {runner=best; best=cost; chosen=d;}
        else runner=min(runner,cost);
    }
    int2 seed=chosen;
    [loop] for(int f=0;f<9;f++) {
        int2 o=int2(f%3-1,f/3-1);
        if(o.x==0 && o.y==0) continue;
        int2 d=seed+o;
        if(abs(d.x)>4 || abs(d.y)>4) continue;
        float cost=0;
        [unroll] for(int j=0;j<9;j++) {
            int2 p=clamp(center+int2(j%3-1,j/3-1)*6,0,grid2-1);
            float4 ref=guides.Load(int3(p-prior-d,0));
            float err=dot(abs(now[j]-ref.rgb),float3(1,1,1));
            cost+=ref.a>.5 ? min(.25,err) : .25;
        }
        cost+=.012*dot(abs(float2(d)),float2(1,1));
        if(cost<best) {runner=best; best=cost; chosen=d;}
        else runner=min(runner,cost);
    }
    if(best>=.77*initial || best>.82 || runner-best<.020) return 0;
    return float4(float2(prior+chosen)-displacement,0,0);
})lab";
        return replace_once(src, old_ref, arm == "refine_hoist" ? hoist_ref : coarse_fine_ref, "refineMotion");
    }

    return src;
}

static ComPtr<ID3DBlob> compile_shader(const std::string& source, const char* entry, const char* profile,
                                       bool ieee_strict = true, bool uma_proxy = false,
                                       bool area_proxy = false, bool wide_refine = false) {
    std::vector<D3D_SHADER_MACRO> defs;
    defs.push_back({"HEXEN_LIVE", "1"});
    if (profile[0] == 'c') defs.push_back({"HEXEN_COMPUTE_PROXY", "1"});
    if (profile[0] == 'c' && uma_proxy) defs.push_back({"HEXEN_UMA_PROXY", "1"});
    if (area_proxy) defs.push_back({"HEXEN_AREA_PROXY", "1"});
    if (wide_refine) defs.push_back({"HEXEN_WIDE_REFINE", "1"});
    defs.push_back({nullptr, nullptr});
    UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | (ieee_strict ? D3DCOMPILE_IEEE_STRICTNESS : 0u);
    ComPtr<ID3DBlob> blob, err;
    HRESULT hr = D3DCompile(source.data(), source.size(), nullptr, defs.data(), nullptr, entry, profile,
                            flags, 0, &blob, &err);
    if (FAILED(hr)) {
        std::string msg = err ? std::string((const char*)err->GetBufferPointer(), err->GetBufferSize()) : "compile error";
        throw std::runtime_error(std::string("D3DCompile ") + entry + ": " + msg);
    }
    return blob;
}

static Json query_capabilities() {
    ComPtr<ID3D12Device> dev;
    hr_check(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)), "D3D12CreateDevice");
    D3D12_FEATURE_DATA_ARCHITECTURE1 arch{};
    hr_check(dev->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1, &arch, sizeof(arch)), "ARCH1");
    D3D12_FEATURE_DATA_D3D12_OPTIONS opts{};
    hr_check(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts)), "OPTIONS");
    auto up = dev->GetCustomHeapProperties(0, D3D12_HEAP_TYPE_UPLOAD);
    auto rb = dev->GetCustomHeapProperties(0, D3D12_HEAP_TYPE_READBACK);
    return {
        {"uma", bool(arch.UMA)},
        {"cache_coherent_uma", bool(arch.CacheCoherentUMA)},
        {"tile_based_renderer", bool(arch.TileBasedRenderer)},
        {"min_precision_support", int(opts.MinPrecisionSupport)},
        {"min_precision_16bit", bool(opts.MinPrecisionSupport & D3D12_SHADER_MIN_PRECISION_SUPPORT_16_BIT)},
        {"upload_custom_cpu_page", int(up.CPUPageProperty)},
        {"upload_custom_pool", int(up.MemoryPoolPreference)},
        {"readback_custom_cpu_page", int(rb.CPUPageProperty)},
        {"readback_custom_pool", int(rb.MemoryPoolPreference)},
    };
}

struct Settings {
    int width, height, out_width, out_height, action, hdr;
    float white;
    int rounded;
};
struct Pose {
    float x, y, gain, age;
    int cx, cy, lock, regional;
};

static constexpr int kW = 2880;
static constexpr int kH = 1800;
static constexpr int kGW = 384;
static constexpr int kGH = 224;
static constexpr int kCW = 384;
static constexpr int kCH = 416;
static constexpr int kFW = 24;
static constexpr int kFH = 14;
static constexpr UINT kCompactPitch = kCW * 8;
static constexpr UINT kGridPitch = kGW * 8;
static constexpr UINT kGridBytes = kGridPitch * kGH;

// Crisp 5x7 uppercase letter strokes ("HEXEN 0123") at 56 px height (8 px stroke) inside [x=2200..2760, y=60..220].
static bool is_bench_hud_letter(int x, int y) {
    static constexpr uint8_t kGlyphs[9][7] = {
        {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, // H
        {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}, // E
        {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}, // X
        {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}, // E
        {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}, // N
        {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, // 0
        {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}, // 1
        {0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F}, // 2
        {0x1E, 0x01, 0x01, 0x0E, 0x01, 0x01, 0x1E}, // 3
    };
    constexpr int kScale = 8; // 40x56 px letters, 8 px strokes
    constexpr int kX0 = 2216, kY0 = 112, kAdv = 58;
    if (y < kY0 || y >= kY0 + 7 * kScale || x < kX0) return false;
    const int rel_x = x - kX0;
    const int gi = rel_x / kAdv;
    const int lx = rel_x - gi * kAdv;
    if (gi < 0 || gi >= 9 || lx >= 5 * kScale) return false;
    const int gx = lx / kScale;
    const int gy = (y - kY0) / kScale;
    return ((kGlyphs[gi][gy] >> (4 - gx)) & 1) != 0;
}

static std::vector<__fp16> make_hdr_scene() {
    std::vector<__fp16> img(size_t(kW) * kH * 4);
    for (int y = 0; y < kH; ++y) {
        for (int x = 0; x < kW; ++x) {
            float v = 0.04f + 0.55f * (0.5f + 0.5f * std::sin(x * 0.031f + y * 0.017f)) *
                                  (0.5f + 0.5f * std::cos(x * 0.013f - y * 0.029f));
            // Sharp edge grid + negative WCG border + >1.0 specular + bright neutral HUD letter shapes
            if ((x % 47 < 3) || (y % 37 < 2)) v += 0.35f;
            float r = v;
            float g = 0.85f * v + 0.08f * std::sin(float(x) * 0.05f);
            float b = 0.72f * v + 0.05f * std::cos(float(y) * 0.07f);
            if (x < 180) r = -0.10f;
            if ((x > 900 && x < 1060 && y > 400 && y < 560) || ((x + y) % 199 == 0)) {
                r = 4.5f;
                g = 3.2f;
                b = 1.6f;
            }
            if (is_bench_hud_letter(x, y)) {
                r = g = b = 1.85f;
            }
            size_t o = (size_t(y) * kW + x) * 4;
            img[o + 0] = __fp16(r);
            img[o + 1] = __fp16(g);
            img[o + 2] = __fp16(b);
            img[o + 3] = __fp16(1.0f);
        }
    }
    return img;
}

static std::vector<__fp16> make_edits(bool zero) {
    std::vector<__fp16> ed(size_t(kGW) * kGH * 4, __fp16(0.0f));
    if (zero) return ed;
    for (int y = 0; y < kGH; ++y) {
        for (int x = 0; x < kGW; ++x) {
            size_t o = (size_t(y) * kGW + x) * 4;
            ed[o + 0] = __fp16(0.14f * std::sin(x * 0.21f + y * 0.13f));
            ed[o + 1] = __fp16(-0.11f * std::cos(x * 0.17f - y * 0.19f));
            ed[o + 2] = __fp16(0.12f * std::sin(x * 0.09f - y * 0.23f));
            ed[o + 3] = __fp16(0.0f);
        }
    }
    return ed;
}

static void cpu_unpack_neon(const void* src, UINT row_pitch, bool check_same,
                            std::vector<float>& first, std::vector<float>& second,
                            bool& out_same, float& out_change) {
    bool same = check_same;
    float change = 0.0f;
    if (check_same) {
        int n = 0;
        for (int y = 4; y < kGH; y += 9) {
            const auto* s = (const __fp16*)((const BYTE*)src + (192 + y) * row_pitch);
            for (int x = 4 + y % 5; x < kGW; x += 11) {
                const float* old = second.data() + 3 * (kGW * y + x);
                float diff = 0.0f;
                for (int k = 0; k < 3; ++k) diff += std::abs(old[k] - float(s[x * 4 + k]));
                change += std::min(0.5f, diff);
                ++n;
            }
        }
        change /= std::max(1, n);
    }
    for (int y = 0; y < kCH; ++y) {
        int w = y < 192 ? 320 : 384;
        const auto* p = (const __fp16*)((const BYTE*)src + y * row_pitch);
        float* q = y < 192 ? first.data() + y * 320 * 3 : second.data() + (y - 192) * kGW * 3;
#if defined(__ARM_NEON) || defined(__aarch64__)
        for (int x = 0; x < w; x += 8) {
            auto v = vld4q_f16(p + 4 * x);
            for (int half = 0; half < 2; ++half) {
                float32x4x3_t rgb;
                for (int k = 0; k < 3; ++k)
                    rgb.val[k] = vcvt_f32_f16(half ? vget_high_f16(v.val[k]) : vget_low_f16(v.val[k]));
                float* dst = q + 3 * x + half * 12;
                if (same) {
                    auto old = vld3q_f32(dst);
                    auto eq = vceqq_f32(old.val[0], rgb.val[0]);
                    for (int k = 1; k < 3; ++k) eq = vandq_u32(eq, vceqq_f32(old.val[k], rgb.val[k]));
                    same = vminvq_u32(eq) != 0;
                }
                vst3q_f32(dst, rgb);
            }
        }
#else
        for (int x = 0; x < w; ++x) {
            for (int k = 0; k < 3; ++k) {
                float v = float(p[4 * x + k]);
                if (same && q[3 * x + k] != v) same = false;
                q[3 * x + k] = v;
            }
        }
#endif
    }
    out_same = same;
    out_change = change;
}

static ComPtr<ID3D12Resource> make_custom_wb_buffer(ID3D12Device* dev, UINT bytes, BYTE** ptr) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_CUSTOM;
    hp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
    hp.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes;
    d.Height = d.DepthOrArraySize = d.MipLevels = d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> b;
    hr_check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON,
                                          nullptr, IID_PPV_ARGS(&b)),
             "custom wb buffer");
    hr_check(b->Map(0, nullptr, reinterpret_cast<void**>(ptr)), "custom wb map");
    return b;
}

struct Dx12ArmResult {
    uint64_t start_qpc = 0, end_qpc = 0, hz = 0;
    Stats proxy_gfx_ms, proxy_compute_ms, refine_ms, upload_ms, reconstruct_ms, total_gpu_ms;
    Stats poll_unpack_us, pack_upload_us;
    size_t zero_edit_identity_diffs = 0;
    size_t nonfinite_count = 0;
    double reconstruct_max_abs_err = 0.0;
    double reconstruct_mean_abs_err = 0.0;
    double flow_exact_match_pct = 100.0;
    double flow_max_abs_err = 0.0;
    size_t readback_diff_bytes = 0;
    double uploads_skipped_pct = 0.0;
};

static std::vector<__fp16> readback_texture_2d(ID3D12Device* dev, ID3D12CommandQueue* queue,
                                               ID3D12GraphicsCommandList* cmd, ID3D12CommandAllocator* alloc,
                                               ID3D12Fence* fence, UINT64& serial,
                                               ID3D12Resource* tex, D3D12_RESOURCE_STATES initial_state,
                                               UINT w, UINT h) {
    const UINT pitch = (w * 8 + 255u) & ~255u;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = uint64_t(pitch) * h;
    d.Height = d.DepthOrArraySize = d.MipLevels = d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> rb;
    hr_check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST,
                                          nullptr, IID_PPV_ARGS(&rb)),
             "readback temp");
    hr_check(alloc->Reset(), "rb alloc reset");
    hr_check(cmd->Reset(alloc, nullptr), "rb cmd reset");
    if (initial_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {tex, 0, initial_state, D3D12_RESOURCE_STATE_COPY_SOURCE};
        cmd->ResourceBarrier(1, &b);
    }
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = tex;
    dst.pResource = rb.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = {0, {DXGI_FORMAT_R16G16B16A16_FLOAT, w, h, 1, pitch}};
    cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    if (initial_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {tex, 0, D3D12_RESOURCE_STATE_COPY_SOURCE, initial_state};
        cmd->ResourceBarrier(1, &b);
    }
    hr_check(cmd->Close(), "rb close");
    ID3D12CommandList* lists[] = {cmd};
    queue->ExecuteCommandLists(1, lists);
    hr_check(queue->Signal(fence, ++serial), "rb signal");
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    hr_check(fence->SetEventOnCompletion(serial, ev), "rb event");
    WaitForSingleObject(ev, 5000);
    CloseHandle(ev);
    BYTE* mapped = nullptr;
    hr_check(rb->Map(0, nullptr, reinterpret_cast<void**>(&mapped)), "rb map");
    std::vector<__fp16> out(size_t(w) * h * 4);
    for (UINT y = 0; y < h; ++y) std::memcpy(out.data() + size_t(y) * w * 4, mapped + size_t(y) * pitch, w * 8);
    rb->Unmap(0, nullptr);
    return out;
}

static Dx12ArmResult run_dx12_arm(const std::string& arm, int warmup, int iters,
                                  const std::vector<__fp16>& scene,
                                  const std::vector<__fp16>& zero_edits,
                                  const std::vector<__fp16>& nonzero_edits) {
    ComPtr<ID3D11Device> d11;
    ComPtr<ID3D11DeviceContext> ctx11;
    ComPtr<ID3D12CommandQueue> direct_queue;
    Dx12Hybrid::create_capture(d11, ctx11, direct_queue);
    ComPtr<IDXGIDevice> dx;
    hr_check(d11.As(&dx), "dxgi");
    ComPtr<IDXGIAdapter> adapter;
    hr_check(dx->GetAdapter(&adapter), "adapter");

    const bool relaxed_ps = (arm == "fp32_relaxed" || arm == "min16float");
    const std::string base_src = build_shader_source("baseline");
    const std::string arm_src = build_shader_source(arm);

    const bool use_uma_proxy = (arm == "dx12_uma_proxy");
    const bool use_discard = (arm == "dx12_discard" || arm == "dx12_host_grid_discard");
    const bool use_host_grid = (arm == "dx12_host_grid" || arm == "dx12_host_grid_discard");
    const bool use_grid_ring = (arm == "dx12_grid_ring" || use_host_grid);
    const bool use_area_proxy = (arm == "dx12_area_proxy" || arm == "dx12_area_wide8");
    const bool use_wide8 = (arm == "dx12_wide8" || arm == "dx12_area_wide8");

    auto build_blobs = [](const std::string& s, bool ps_strict, bool uma = false, bool area = false, bool wide8 = false) {
        return std::make_tuple(compile_shader(s, "vs", "vs_5_0", true, false, area, wide8),
                               compile_shader(s, "ps", "ps_5_0", ps_strict, false, area, wide8),
                               compile_shader(s, "csProxy", "cs_5_0", true, uma, area, wide8),
                               area ? compile_shader(s, "csAreaMid", "cs_5_0", true, uma, true, wide8) : ComPtr<ID3DBlob>{});
    };
    auto [b_vs, b_ps, b_cs, b_mid] = build_blobs(base_src, true);
    auto [a_vs, a_ps, a_cs, a_mid] = (relaxed_ps || arm == "refine_hoist" || arm == "refine_coarse_fine" ||
                                      use_uma_proxy || use_area_proxy || use_wide8)
        ? build_blobs(arm_src, !relaxed_ps, use_uma_proxy, use_area_proxy, use_wide8)
        : std::make_tuple(b_vs, b_ps, b_cs, b_mid);

    // Optional lab DXIL from the local DXC study. Keep the FXC reference and
    // precision-matched proxy unchanged. Never load shader files in the player.
    const bool specialized=arm=="fxc-final" || arm=="dxc-final";
    if (arm=="fxc-final") {
        a_ps=compile_shader(base_src,"psFinal","ps_5_0");
    }
    if (arm=="dxc32" || arm=="dxc16" || arm=="dxc-final") {
        auto load=[](const std::string& path) {
            std::ifstream f(path,std::ios::binary|std::ios::ate);
            const auto size=f.tellg();
            if (!f || size<=0 || size>4*1024*1024) throw std::runtime_error("Missing or invalid lab DXIL");
            ComPtr<ID3DBlob> blob;
            hr_check(D3DCreateBlob(size_t(size), &blob),"DXIL blob");
            f.seekg(0);
            if (!f.read(static_cast<char*>(blob->GetBufferPointer()),size)) throw std::runtime_error("Short DXIL");
            return blob;
        };
        a_vs=load("vs.dxil");
        a_ps=load(arm+".dxil");
    }

    // Construct Dx12Hybrid for baseline reference parity & arm execution.
    hexen::ProxyRouter::Stats router_stats;
    Dx12Hybrid gpu(adapter.Get(), d11.Get(), ctx11.Get(), kW, kH, a_vs.Get(), a_ps.Get(),
                   direct_queue.Get(), false, false, a_cs.Get(), &router_stats, nullptr,
                   320, 192, 384, 224, Dx12Hybrid::kGridFmt, nullptr,
                   use_uma_proxy, use_grid_ring, use_host_grid, use_discard,
                   a_mid.Get(), use_area_proxy ? a_cs.Get() : nullptr);

    const bool use_dirty_skip = (specialized || arm == "dirty_skip" || arm=="dxc32" || arm=="dxc16" ||
                                 use_uma_proxy || use_grid_ring);
    const bool use_custom_wb = (arm == "uma_custom_wb");

    if (use_custom_wb) {
        D3D12_FEATURE_DATA_ARCHITECTURE1 arch{};
        hr_check(gpu.dev->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1, &arch, sizeof(arch)), "arch1");
        if (!arch.UMA || !arch.CacheCoherentUMA) throw std::runtime_error("UMA CacheCoherent unsupported");
        for (UINT i = 0; i < Dx12Hybrid::slots; ++i) {
            gpu.ring[i].upload = make_custom_wb_buffer(gpu.dev.Get(), 2 * Dx12Hybrid::gridBytes, &gpu.ring[i].write);
            gpu.ring[i].read = make_custom_wb_buffer(gpu.dev.Get(), Dx12Hybrid::pitch * kCH, &gpu.ring[i].mapped);
        }
    }

    // Offscreen 2880x1800 base source textures (pair shifted by 2px so refineMotion always executes search)
    D3D11_TEXTURE2D_DESC td{UINT(kW), UINT(kH), 1, 1, Dx12Hybrid::kGridFmt, {1, 0}, D3D11_USAGE_DEFAULT,
                            D3D11_BIND_SHADER_RESOURCE, 0, 0};
    D3D11_SUBRESOURCE_DATA sd0{scene.data(), UINT(kW * 8), 0};
    ComPtr<ID3D11Texture2D> src_tex[2];
    hr_check(d11->CreateTexture2D(&td, &sd0, &src_tex[0]), "src0");
    std::vector<__fp16> scene_shifted(scene.size());
    for (int y = 0; y < kH; ++y) {
        int sy = std::clamp(y - 6, 0, kH - 1);
        for (int x = 0; x < kW; ++x) {
            int sx = std::clamp(x - 14, 0, kW - 1);
            std::memcpy(&scene_shifted[(size_t(y) * kW + x) * 4], &scene[(size_t(sy) * kW + sx) * 4], 8);
        }
    }
    D3D11_SUBRESOURCE_DATA sd1{scene_shifted.data(), UINT(kW * 8), 0};
    hr_check(d11->CreateTexture2D(&td, &sd1, &src_tex[1]), "src1");

    // Offscreen 2880x1800 render target + RTV heap (replacing DXGI swapchain for headless locked execution)
    auto rt_tex = gpu.texture(kW, kH, false, true);
    ComPtr<ID3D12DescriptorHeap> rt_heap;
    D3D12_DESCRIPTOR_HEAP_DESC rt_hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    hr_check(gpu.dev->CreateDescriptorHeap(&rt_hd, IID_PPV_ARGS(&rt_heap)), "rtv heap");
    gpu.dev->CreateRenderTargetView(rt_tex.Get(), nullptr, rt_heap->GetCPUDescriptorHandleForHeapStart());

    // Reference baseline PSOs (when arm modifies shaders) so we can diff GPU vs baseline GPU in-process
    ComPtr<ID3D12PipelineState> base_pso;
    if (a_ps.Get() != b_ps.Get()) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = gpu.root.Get();
        pd.VS = {b_vs->GetBufferPointer(), b_vs->GetBufferSize()};
        pd.PS = {b_ps->GetBufferPointer(), b_ps->GetBufferSize()};
        pd.SampleMask = UINT_MAX;
        pd.SampleDesc.Count = 1;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable = TRUE;
        auto& rt = pd.BlendState.RenderTarget[0];
        rt.SrcBlend = rt.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt.DestBlend = rt.DestBlendAlpha = D3D12_BLEND_ZERO;
        rt.BlendOp = rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = Dx12Hybrid::kGridFmt;
        hr_check(gpu.dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&base_pso)), "base pso");
    } else {
        base_pso = gpu.pso;
    }

    // Build initial proxy guides from scene[0] into guides buffer (non-zero shifted texture so refineMotion runs!)
    auto fill_guides_from_scene = [&](std::vector<__fp16>& guides_out, ID3D11Texture2D* tex) {
        Dx12Hybrid::Lease l;
        gpu.split_proxy = false;
        gpu.router.state = hexen::ProxyRouter::State::Graphics;
        if (!gpu.begin(tex, 0, 0, &l)) throw std::runtime_error("begin guide failed");
        UINT i = UINT(gpu.pending);
        auto& s = gpu.ring[i];
        hr_check(s.allocator->Reset(), "guide alloc");
        hr_check(s.list->Reset(s.allocator.Get(), use_area_proxy ? nullptr : base_pso.Get()), "guide list");
        Settings prm{kW, kH, kCW, kCH, 1, 1, 2.0f, 1};
        Pose pose{};
        if (use_area_proxy) {
            gpu.dispatch_area_proxy(s.list.Get(), i, prm, pose, D3D12_RESOURCE_STATE_COMMON);
        } else {
            s.list->SetGraphicsRootSignature(gpu.root.Get());
            ID3D12DescriptorHeap* heaps[] = {gpu.srv.Get()};
            s.list->SetDescriptorHeaps(1, heaps);
            s.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            Dx12Hybrid::barrier(s, s.compact.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
            D3D12_VIEWPORT vp{0, 0, float(kCW), float(kCH), 0, 1};
            D3D12_RECT sc{0, 0, kCW, kCH};
            s.list->RSSetViewports(1, &vp);
            s.list->RSSetScissorRects(1, &sc);
            auto rtv = gpu.target(3 * i);
            s.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            auto tab = gpu.srv->GetGPUDescriptorHandleForHeapStart();
            tab.ptr += gpu.si * (15 * i);
            auto gv = gpu.grid_view();
            s.list->SetGraphicsRoot32BitConstants(0, 8, &prm, 0);
            s.list->SetGraphicsRoot32BitConstants(1, 8, &pose, 0);
            s.list->SetGraphicsRoot32BitConstants(2, 8, &gv, 0);
            s.list->SetGraphicsRootDescriptorTable(3, tab);
            s.list->DrawInstanced(3, 1, 0, 0);
            Dx12Hybrid::barrier(s, s.compact.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
            auto src_l = Dx12Hybrid::location(s.compact.Get()),
                 dst_l = Dx12Hybrid::location(s.read.Get(), gpu.compact_w, gpu.compact_h, gpu.compact_pitch);
            s.list->CopyTextureRegion(&dst_l, 0, 0, 0, &src_l, nullptr);
            Dx12Hybrid::barrier(s, s.compact.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
        Dx12Hybrid::barrier(s, rt_tex.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        hr_check(s.list->Close(), "guide close");
        ID3D12CommandList* lists[] = {s.list.Get()};
        gpu.queue->ExecuteCommandLists(1, lists);
        hr_check(gpu.queue->Signal(gpu.completed.Get(), ++gpu.serial), "guide sig");
        s.done = gpu.serial;
        hr_check(l.release(), "guide lease");
        while (gpu.retired() < gpu.serial) Sleep(0);
        guides_out.resize(size_t(kGW) * kGH * 4);
        for (int y = 0; y < kGH; ++y) {
            std::memcpy(guides_out.data() + size_t(y) * kGW * 4, s.mapped + size_t(192 + y) * Dx12Hybrid::pitch, kGW * 8);
        }
        s.current_input = nullptr;
        gpu.pending = -1;
    };

    std::vector<__fp16> guides_ref;
    fill_guides_from_scene(guides_ref, src_tex[0].Get());
    // Punch deterministic invalid hole for regional lock testing
    for (int y = 90; y < 120; ++y)
        for (int x = 140; x < 170; ++x)
            guides_ref[(size_t(y) * kGW + x) * 4 + 3] = __fp16(0.0f);

    // Build GPU timestamp heaps:
    // Direct queue heap: [0] proxy_start [1] proxy_end [2] upload_start [3] upload_end
    //                    [4] refine_start [5] refine_end [6] reconstruct_start [7] reconstruct_end
    // Compute queue heap: [0] cs_start [1] cs_end
    UINT64 direct_hz = 0, compute_hz = 0;
    hr_check(gpu.queue->GetTimestampFrequency(&direct_hz), "direct hz");
    hr_check(gpu.compute->GetTimestampFrequency(&compute_hz), "compute hz");
    constexpr UINT kSlots = Dx12Hybrid::slots;
    ComPtr<ID3D12QueryHeap> direct_qh, compute_qh;
    D3D12_QUERY_HEAP_DESC qhd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kSlots * 8, 0};
    hr_check(gpu.dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&direct_qh)), "direct qh");
    qhd.Count = kSlots * 2;
    hr_check(gpu.dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&compute_qh)), "compute qh");
    BYTE* direct_ts_ptr = nullptr;
    BYTE* compute_ts_ptr = nullptr;
    auto direct_ts_buf = gpu.buffer(kSlots * 8 * sizeof(UINT64), false, &direct_ts_ptr);
    auto compute_ts_buf = gpu.buffer(kSlots * 2 * sizeof(UINT64), false, &compute_ts_ptr);
    auto* direct_ts = reinterpret_cast<const UINT64*>(direct_ts_ptr);
    auto* compute_ts = reinterpret_cast<const UINT64*>(compute_ts_ptr);

    // Helper to execute one full offscreen frame using chosen PSO (arm or baseline reference), recording timestamps cleanly
    UINT64 slot_grid_version[kSlots]{};
    auto submit_offscreen = [&](ID3D12PipelineState* pso_to_use, ID3D11Texture2D* tex,
                                const std::vector<__fp16>& ed, const std::vector<__fp16>& gd,
                                uint64_t grid_version, bool async_proxy, bool do_proxy_gfx,
                                bool do_refine, bool record_ts, double& pack_us_out, bool& skipped_upload_out) {
        gpu.router.state = async_proxy ? hexen::ProxyRouter::State::Compute : hexen::ProxyRouter::State::Graphics;
        Dx12Hybrid::Lease lease;
        while (!gpu.begin(tex, 0, 0, &lease)) Sleep(0);
        UINT i = UINT(gpu.pending);
        auto& s = gpu.ring[i];

        if (async_proxy) {
            auto* ccmd = s.compute_list.Get();
            hr_check(s.compute_alloc->Reset(), "cs alloc");
            hr_check(ccmd->Reset(s.compute_alloc.Get(), gpu.area_proxy ? gpu.mid_pso.Get() : gpu.compute_pso.Get()), "cs list");
            if (gpu.area_proxy) {
                if (record_ts) ccmd->EndQuery(compute_qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * i);
                Settings prm{kW, kH, kCW, kCH, 1, 1, 2.0f, 1};
                Pose pose{};
                gpu.dispatch_area_proxy(ccmd, i, prm, pose, D3D12_RESOURCE_STATE_COMMON);
            } else {
                ccmd->SetComputeRootSignature(gpu.compute_root.Get());
                ID3D12DescriptorHeap* heaps[] = {gpu.srv.Get()};
                ccmd->SetDescriptorHeaps(1, heaps);
                Settings prm{kW, kH, kCW, kCH, 1, 1, 2.0f, 1};
                Pose pose{};
                auto gv = gpu.grid_view();
                ccmd->SetComputeRoot32BitConstants(0, 8, &prm, 0);
                ccmd->SetComputeRoot32BitConstants(1, 8, &pose, 0);
                ccmd->SetComputeRoot32BitConstants(2, 8, &gv, 0);
                auto t0 = gpu.srv->GetGPUDescriptorHandleForHeapStart();
                t0.ptr += gpu.si * 15 * i;
                auto t1 = gpu.srv->GetGPUDescriptorHandleForHeapStart();
                t1.ptr += gpu.si * (15 * kSlots + 2 * i);
                ccmd->SetComputeRootDescriptorTable(3, t0);
                ccmd->SetComputeRootDescriptorTable(4, t1);
                if (record_ts) ccmd->EndQuery(compute_qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * i);
                D3D12_RESOURCE_BARRIER b1{};
                b1.Transition = {s.compact.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
                ccmd->ResourceBarrier(1, &b1);
                if (gpu.discard_targets) ccmd->DiscardResource(s.compact.Get(), nullptr);
                ccmd->Dispatch(kCW / 8, kCH / 8, 1);
                if (gpu.uma_proxy) {
                    b1.Transition = {s.compact.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON};
                    ccmd->ResourceBarrier(1, &b1);
                } else {
                    b1.Transition = {s.compact.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
                    ccmd->ResourceBarrier(1, &b1);
                    auto from = Dx12Hybrid::location(s.compact.Get()),
                         to = Dx12Hybrid::location(s.read.Get(), gpu.compact_w, gpu.compact_h, gpu.compact_pitch);
                    ccmd->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                    b1.Transition = {s.compact.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON};
                    ccmd->ResourceBarrier(1, &b1);
                }
            }
            if (record_ts) {
                ccmd->EndQuery(compute_qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * i + 1);
                ccmd->ResolveQueryData(compute_qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * i, 2,
                                       compute_ts_buf.Get(), 2 * i * sizeof(UINT64));
            }
            hr_check(ccmd->Close(), "cs close");
            ID3D12CommandList* clists[] = {ccmd};
            gpu.compute->ExecuteCommandLists(1, clists);
            hr_check(gpu.compute->Signal(gpu.proxy_done.Get(), gpu.serial), "cs sig");
            s.proxy = gpu.serial;
            hr_check(gpu.queue->Wait(gpu.proxy_done.Get(), gpu.serial), "join cs");
            ++gpu.serial;
        }

        hr_check(s.allocator->Reset(), "dir alloc");
        auto* cmd = s.list.Get();
        hr_check(cmd->Reset(s.allocator.Get(), specialized ? base_pso.Get() : pso_to_use), "dir list");
        cmd->SetGraphicsRootSignature(gpu.root.Get());
        ID3D12DescriptorHeap* heaps[] = {gpu.srv.Get()};
        cmd->SetDescriptorHeaps(1, heaps);
        cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        auto gv = gpu.grid_view();
        auto draw_pass = [&](UINT pass, D3D12_CPU_DESCRIPTOR_HANDLE rt_h, int w, int h, int action, Pose pose) {
            Settings prm{kW, kH, w, h, action, 1, 2.0f, 1};
            D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
            D3D12_RECT sc{0, 0, w, h};
            cmd->RSSetViewports(1, &vp);
            cmd->RSSetScissorRects(1, &sc);
            cmd->OMSetRenderTargets(1, &rt_h, FALSE, nullptr);
            auto tab = gpu.srv->GetGPUDescriptorHandleForHeapStart();
            tab.ptr += gpu.si * (15 * i + 5 * pass);
            cmd->SetGraphicsRoot32BitConstants(0, 8, &prm, 0);
            cmd->SetGraphicsRoot32BitConstants(1, 8, &pose, 0);
            cmd->SetGraphicsRoot32BitConstants(2, 8, &gv, 0);
            cmd->SetGraphicsRootDescriptorTable(3, tab);
            cmd->DrawInstanced(3, 1, 0, 0);
        };

        constexpr auto read = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        constexpr auto rt = D3D12_RESOURCE_STATE_RENDER_TARGET;
        constexpr auto copy = D3D12_RESOURCE_STATE_COPY_SOURCE;
        constexpr auto common = D3D12_RESOURCE_STATE_COMMON;
        const UINT qbase = 8 * i;

        bool direct_area_read = false;
        if (!async_proxy && do_proxy_gfx) {
            if (record_ts) cmd->EndQuery(direct_qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qbase + 0);
            if (gpu.area_proxy) {
                Settings prm{kW, kH, kCW, kCH, 1, 1, 2.0f, 1};
                Pose pose{};
                gpu.dispatch_area_proxy(cmd, i, prm, pose, read);
                direct_area_read = true;
                if (s.current_input)
                    Dx12Hybrid::barrier(s, s.current_input, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, read);
                cmd->SetGraphicsRootSignature(gpu.root.Get());
                cmd->SetPipelineState(pso_to_use);
                cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            } else {
                if (pso_to_use != base_pso.Get()) cmd->SetPipelineState(base_pso.Get());
                Dx12Hybrid::barrier(s, s.compact.Get(), common, rt);
                if (gpu.discard_targets) cmd->DiscardResource(s.compact.Get(), nullptr);
                draw_pass(0, gpu.target(3 * i), kCW, kCH, 1, Pose{});
                Dx12Hybrid::barrier(s, s.compact.Get(), rt, copy);
                if (gpu.uma_proxy) Dx12Hybrid::barrier(s, s.read.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                auto src_l = Dx12Hybrid::location(s.compact.Get()),
                     dst_l = Dx12Hybrid::location(s.read.Get(), gpu.compact_w, gpu.compact_h, gpu.compact_pitch);
                cmd->CopyTextureRegion(&dst_l, 0, 0, 0, &src_l, nullptr);
                if (gpu.uma_proxy) Dx12Hybrid::barrier(s, s.read.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                Dx12Hybrid::barrier(s, s.compact.Get(), copy, common);
                if (!specialized && pso_to_use != base_pso.Get()) cmd->SetPipelineState(pso_to_use);
            }
            if (record_ts) cmd->EndQuery(direct_qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qbase + 1);
            s.proxy = gpu.serial;
        }

        const uint64_t t_pack0 = qpc_now();
        int used_pair = -1;
        bool need_upload = false;
        if (record_ts) cmd->EndQuery(direct_qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qbase + 2);
        if (gpu.grid_ring) {
            const uint64_t prev_uploads = gpu.grid_uploads + gpu.host_grid_writes;
            if (!gpu.host_grid && grid_version) {
                bool cached = false;
                for (UINT k = 0; k < Dx12Hybrid::slots; ++k) if (gpu.pairs[k].version == grid_version) cached = true;
                if (!cached) {
                    if (BYTE* dst = gpu.pack_target(grid_version)) {
                        std::memcpy(dst, ed.data(), kGridBytes);
                        std::memcpy(dst + gpu.grid_bytes, gd.data(), kGridBytes);
                    }
                }
            }
            used_pair = gpu.prepare_pair(cmd, i, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                         ed.data(), gd.data(), grid_version);
            need_upload = (gpu.grid_uploads + gpu.host_grid_writes) > prev_uploads;
            skipped_upload_out = !need_upload;
        } else {
            need_upload = !use_dirty_skip || (grid_version == 0) || (slot_grid_version[i] != grid_version);
            skipped_upload_out = !need_upload;
            if (need_upload) {
                auto up = [&](ID3D12Resource* target, const std::vector<__fp16>& data, UINT off) {
                    std::memcpy(s.write + off, data.data(), kGridBytes);
                    Dx12Hybrid::barrier(s, target, common, D3D12_RESOURCE_STATE_COPY_DEST);
                    auto a = Dx12Hybrid::location(s.upload.Get(), kGW, kGH, kGridPitch, off), b = Dx12Hybrid::location(target);
                    cmd->CopyTextureRegion(&b, 0, 0, 0, &a, nullptr);
                    Dx12Hybrid::barrier(s, target, D3D12_RESOURCE_STATE_COPY_DEST, common);
                };
                up(s.edit.Get(), ed, 0);
                up(s.guide.Get(), gd, kGridBytes);
                slot_grid_version[i] = grid_version;
            }
        }
        pack_us_out = double(qpc_now() - t_pack0) * 1e6 / double(qpc_hz());
        if (record_ts) cmd->EndQuery(direct_qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qbase + 3);

        Pose pose{1.0f, -0.5f, 1.35f, 1.0f, 0, 0, 1, 3};
        if (do_refine) {
            if (record_ts) cmd->EndQuery(direct_qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qbase + 4);
            Dx12Hybrid::barrier(s, s.flow.Get(), common, rt);
            if (gpu.discard_targets) cmd->DiscardResource(s.flow.Get(), nullptr);
            draw_pass(1, gpu.target(3 * i + 1), kFW, kFH, 2, pose);
            Dx12Hybrid::barrier(s, s.flow.Get(), rt, common);
            if (record_ts) cmd->EndQuery(direct_qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qbase + 5);
            pose.regional |= 4;
        }

        if (record_ts) cmd->EndQuery(direct_qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qbase + 6);
        if (specialized && pso_to_use != base_pso.Get()) cmd->SetPipelineState(pso_to_use);
        // rt_tex stays in RENDER_TARGET between frames except when read back outside timing
        if (gpu.discard_targets) cmd->DiscardResource(rt_tex.Get(), nullptr);
        draw_pass(2, rt_heap->GetCPUDescriptorHandleForHeapStart(), kW, kH, 7, pose);
        if (record_ts) {
            cmd->EndQuery(direct_qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qbase + 7);
            cmd->ResolveQueryData(direct_qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qbase, 8,
                                  direct_ts_buf.Get(), qbase * sizeof(UINT64));
        }

        if (direct_area_read) {
            Dx12Hybrid::barrier(s, s.compact.Get(), read, common);
            if (s.current_input) Dx12Hybrid::barrier(s, s.current_input, read, common);
        }
        hr_check(cmd->Close(), "dir close");
        ID3D12CommandList* lists[] = {cmd};
        gpu.queue->ExecuteCommandLists(1, lists);
        hr_check(gpu.queue->Signal(gpu.completed.Get(), gpu.serial), "dir sig");
        s.done = gpu.serial;
        if (used_pair >= 0) gpu.pairs[used_pair].retired = std::max(gpu.pairs[used_pair].retired, gpu.serial);
        hr_check(lease.release(), "lease rel");
        s.current_input = nullptr;
        gpu.pending = -1;
        return i;
    };

    auto drain_gpu = [&]() {
        while (gpu.retired() < gpu.serial) Sleep(0);
    };

    Dx12ArmResult res{};
    res.hz = qpc_hz();

    // 1. Zero-edit identity verification
    double dummy_us = 0;
    bool dummy_skip = false;
    submit_offscreen(gpu.pso.Get(), src_tex[0].Get(), zero_edits, guides_ref, 100, false, true, false, false, dummy_us, dummy_skip);
    drain_gpu();
    auto zero_out = readback_texture_2d(gpu.dev.Get(), gpu.queue.Get(), gpu.ring[0].list.Get(), gpu.ring[0].allocator.Get(),
                                        gpu.completed.Get(), gpu.serial, rt_tex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, kW, kH);
    for (size_t idx = 0; idx < zero_out.size(); ++idx) {
        if ((idx & 3) == 3) continue;
        if (zero_out[idx] != scene[idx]) ++res.zero_edit_identity_diffs;
    }

    // 2. Non-zero HDR + active shifted refineMotion parity against reference baseline PSO
    UINT base_slot = submit_offscreen(base_pso.Get(), src_tex[1].Get(), nonzero_edits, guides_ref, 101, false, true, true, false, dummy_us, dummy_skip);
    drain_gpu();
    std::vector<BYTE> ref_proxy(gpu.ring[base_slot].mapped, gpu.ring[base_slot].mapped + kCH * Dx12Hybrid::pitch);
    auto ref_flow = readback_texture_2d(gpu.dev.Get(), gpu.queue.Get(), gpu.ring[base_slot].list.Get(), gpu.ring[base_slot].allocator.Get(),
                                        gpu.completed.Get(), gpu.serial, gpu.ring[base_slot].flow.Get(), D3D12_RESOURCE_STATE_COMMON, kFW, kFH);
    auto ref_out = readback_texture_2d(gpu.dev.Get(), gpu.queue.Get(), gpu.ring[base_slot].list.Get(), gpu.ring[base_slot].allocator.Get(),
                                       gpu.completed.Get(), gpu.serial, rt_tex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, kW, kH);

    // Run arm parity capture
    UINT arm_slot = submit_offscreen(gpu.pso.Get(), src_tex[1].Get(), nonzero_edits, guides_ref, 102, false, true, true, false, dummy_us, dummy_skip);
    drain_gpu();
    // Validate custom WB readback coherence over async compute as well
    UINT arm_cs_slot = submit_offscreen(gpu.pso.Get(), src_tex[1].Get(), nonzero_edits, guides_ref, 103, true, false, true, false, dummy_us, dummy_skip);
    drain_gpu();

    const BYTE* arm_proxy_bytes = gpu.ring[arm_slot].mapped;
    const BYTE* ref_proxy_bytes = ref_proxy.data();
    for (int y = 0; y < kCH; ++y) {
        UINT w = y < 192 ? 320 : 384;
        const BYTE* a_row = arm_proxy_bytes + size_t(y) * Dx12Hybrid::pitch;
        const BYTE* r_row = ref_proxy_bytes + size_t(y) * Dx12Hybrid::pitch;
        const BYTE* c_row = gpu.ring[arm_cs_slot].mapped + size_t(y) * Dx12Hybrid::pitch;
        for (UINT b = 0; b < w * 8; ++b) {
            if (use_area_proxy) {
                if (a_row[b] != c_row[b]) ++res.readback_diff_bytes;
            } else if (a_row[b] != r_row[b] || c_row[b] != r_row[b]) {
                ++res.readback_diff_bytes;
            }
        }
    }

    auto arm_flow = readback_texture_2d(gpu.dev.Get(), gpu.queue.Get(), gpu.ring[arm_slot].list.Get(), gpu.ring[arm_slot].allocator.Get(),
                                        gpu.completed.Get(), gpu.serial, gpu.ring[arm_slot].flow.Get(), D3D12_RESOURCE_STATE_COMMON, kFW, kFH);
    auto arm_out = readback_texture_2d(gpu.dev.Get(), gpu.queue.Get(), gpu.ring[arm_slot].list.Get(), gpu.ring[arm_slot].allocator.Get(),
                                       gpu.completed.Get(), gpu.serial, rt_tex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, kW, kH);

    // Check reconstruct parity
    double abs_sum = 0.0;
    size_t rgb_n = 0;
    for (size_t idx = 0; idx < arm_out.size(); ++idx) {
        if ((idx & 3) == 3) continue;
        float av = float(arm_out[idx]), rv = float(ref_out[idx]);
        if (!std::isfinite(av)) ++res.nonfinite_count;
        double e = std::abs(double(av) - double(rv));
        res.reconstruct_max_abs_err = std::max(res.reconstruct_max_abs_err, e);
        abs_sum += e;
        ++rgb_n;
    }
    res.reconstruct_mean_abs_err = abs_sum / std::max<size_t>(1, rgb_n);

    // Check flow parity
    size_t flow_exact = 0, flow_tiles = size_t(kFW) * kFH;
    for (size_t t = 0; t < flow_tiles; ++t) {
        float ax = float(arm_flow[t * 4 + 0]), ay = float(arm_flow[t * 4 + 1]);
        float rx = float(ref_flow[t * 4 + 0]), ry = float(ref_flow[t * 4 + 1]);
        if (ax == rx && ay == ry) ++flow_exact;
        res.flow_max_abs_err = std::max({res.flow_max_abs_err, std::abs(double(ax - rx)), std::abs(double(ay - ry))});
    }
    res.flow_exact_match_pct = 100.0 * double(flow_exact) / double(flow_tiles);

    // Also verify dirty_skip skips produce exact output after a multi-frame cadence across 3 slots
    if (use_dirty_skip) {
        std::fill(std::begin(slot_grid_version), std::end(slot_grid_version), 0);
        // Frame 1: v=1 on slot 0 (uploads)
        submit_offscreen(gpu.pso.Get(), src_tex[1].Get(), nonzero_edits, guides_ref, 200, false, true, false, false, dummy_us, dummy_skip);
        drain_gpu();
        // Frame 2: v=2 on slot 1 (uploads zero)
        submit_offscreen(gpu.pso.Get(), src_tex[0].Get(), zero_edits, guides_ref, 201, false, true, false, false, dummy_us, dummy_skip);
        drain_gpu();
        // Frame 3: v=3 on slot 2 (uploads zero)
        submit_offscreen(gpu.pso.Get(), src_tex[0].Get(), zero_edits, guides_ref, 202, false, true, false, false, dummy_us, dummy_skip);
        drain_gpu();
        // Frame 4: v=3 on slot 0 again (MUST overwrite stale slot 0 v=200 with v=202 in per-slot mode!)
        submit_offscreen(gpu.pso.Get(), src_tex[0].Get(), zero_edits, guides_ref, 202, false, true, false, false, dummy_us, dummy_skip);
        drain_gpu();
        if (!use_grid_ring && dummy_skip) throw std::runtime_error("dirty_skip failed to update stale slot");
        // Frame 5: v=3 on slot 0 after 2 more frames (now v=202 IS already in slot 0 -> MUST skip and STILL be zero diff!)
        submit_offscreen(gpu.pso.Get(), src_tex[0].Get(), zero_edits, guides_ref, 202, false, true, false, false, dummy_us, dummy_skip);
        submit_offscreen(gpu.pso.Get(), src_tex[0].Get(), zero_edits, guides_ref, 202, false, true, false, false, dummy_us, dummy_skip);
        submit_offscreen(gpu.pso.Get(), src_tex[0].Get(), zero_edits, guides_ref, 202, false, true, false, false, dummy_us, dummy_skip);
        drain_gpu();
        if (!dummy_skip) throw std::runtime_error("dirty_skip did not skip matching slot version");
        if (use_grid_ring && gpu.grid_reuses == 0) throw std::runtime_error("grid_ring failed to reuse cached pair");
        auto check_zero = readback_texture_2d(gpu.dev.Get(), gpu.queue.Get(), gpu.ring[0].list.Get(), gpu.ring[0].allocator.Get(),
                                              gpu.completed.Get(), gpu.serial, rt_tex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, kW, kH);
        for (size_t idx = 0; idx < check_zero.size(); ++idx) {
            if ((idx & 3) != 3 && check_zero[idx] != scene[idx]) ++res.zero_edit_identity_diffs;
        }
    }

    // 3. Timed benchmark: realistic 60-frame cadence (1 new NPU update every 5 display frames -> 120 Hz display vs 24 Hz NPU)
    // Plus 60-frame full-active graphics/compute isolation so every stage has full stats.
    std::vector<float> first_buf(320 * 192 * 3, 0.0f), second_buf(kGW * kGH * 3, 0.0f);
    std::vector<double> v_gfx, v_cs, v_ref, v_up, v_rec, v_tot, v_unpack, v_pack;
    v_gfx.reserve(iters);
    v_cs.reserve(iters);
    v_ref.reserve(iters);
    v_up.reserve(iters);
    v_rec.reserve(iters);
    v_tot.reserve(iters);
    v_unpack.reserve(iters);
    v_pack.reserve(iters);

    std::fill(std::begin(slot_grid_version), std::end(slot_grid_version), 0);
    if (gpu.grid_ring) gpu.invalidate_grids();
    // Warmup
    for (int f = 0; f < warmup; ++f) {
        submit_offscreen(gpu.pso.Get(), src_tex[(f & 1)].Get(), nonzero_edits, guides_ref, 1000 + (f / 5),
                         (f % 2) == 1, (f % 2) == 0, true, false, dummy_us, dummy_skip);
        drain_gpu();
    }

    size_t skip_cnt = 0;
    std::vector<__fp16> cur_edit = nonzero_edits;
    res.start_qpc = qpc_now();
    for (int f = 0; f < iters; ++f) {
        const uint64_t ver = 2000 + uint64_t(f / 5); // 24 Hz NPU cadence at 120 Hz display
        const bool async_cs = (f % 2) == 1;
        // Toggle slightly each version so data stays fresh
        cur_edit[0] = __fp16(0.05f + 0.001f * float(ver % 10));
        double pack_us = 0;
        bool skipped = false;
        UINT slot = submit_offscreen(gpu.pso.Get(), src_tex[1].Get(), cur_edit, guides_ref, ver,
                                     async_cs, !async_cs, true, true, pack_us, skipped);
        drain_gpu();
        if (skipped) ++skip_cnt;

        // Time NEON proxy unpack immediately after fence completion (realistic poll() step)
        bool same_out = false;
        float change_out = 0.0f;
        const uint64_t u0 = qpc_now();
        cpu_unpack_neon(gpu.ring[slot].mapped, Dx12Hybrid::pitch, f > 0, first_buf, second_buf, same_out, change_out);
        const double unpack_us = double(qpc_now() - u0) * 1e6 / double(qpc_hz());

        const UINT q = 8 * slot;
        auto dms = [&](UINT a, UINT b) {
            return double(direct_ts[q + b] - direct_ts[q + a]) * 1000.0 / double(direct_hz);
        };
        auto cms = [&](UINT s) {
            return double(compute_ts[2 * s + 1] - compute_ts[2 * s]) * 1000.0 / double(compute_hz);
        };
        double proxy_t = async_cs ? cms(slot) : dms(0, 1);
        double up_t = dms(2, 3);
        double ref_t = dms(4, 5);
        double rec_t = dms(6, 7);
        double dir_tot = dms(async_cs ? 2 : 0, 7);

        if (async_cs) v_cs.push_back(proxy_t);
        else v_gfx.push_back(proxy_t);
        v_up.push_back(up_t);
        v_ref.push_back(ref_t);
        v_rec.push_back(rec_t);
        v_tot.push_back(async_cs ? (proxy_t + dir_tot) : dir_tot);
        v_unpack.push_back(unpack_us);
        v_pack.push_back(pack_us);
    }
    res.end_qpc = qpc_now();

    res.proxy_gfx_ms = summarize(v_gfx);
    res.proxy_compute_ms = summarize(v_cs);
    res.upload_ms = summarize(v_up);
    res.refine_ms = summarize(v_ref);
    res.reconstruct_ms = summarize(v_rec);
    res.total_gpu_ms = summarize(v_tot);
    res.poll_unpack_us = summarize(v_unpack);
    res.pack_upload_us = summarize(v_pack);
    res.uploads_skipped_pct = 100.0 * double(skip_cnt) / double(iters);
    return res;
}

static Dx12ArmResult run_dx11_arm(const std::string& arm, int warmup, int iters,
                                  const std::vector<__fp16>& scene,
                                  const std::vector<__fp16>& zero_edits,
                                  const std::vector<__fp16>& nonzero_edits) {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    hr_check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                               D3D11_SDK_VERSION, &dev, nullptr, &ctx),
             "D3D11CreateDevice");

    const std::string src = build_shader_source("baseline");
    auto vs_blob = compile_shader(src, "vs", "vs_5_0");
    auto ps_blob = compile_shader(src, "ps", "ps_5_0");
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    hr_check(dev->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &vs), "vs11");
    hr_check(dev->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &ps), "ps11");

    const bool is_dynamic = (arm == "dx11_dynamic");
    auto make_tex = [&](int w, int h, UINT bind, D3D11_USAGE usage = D3D11_USAGE_DEFAULT, UINT cpu_acc = 0,
                        const void* init_data = nullptr, UINT init_pitch = 0) {
        D3D11_TEXTURE2D_DESC d{UINT(w), UINT(h), 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, usage, bind, cpu_acc, 0};
        D3D11_SUBRESOURCE_DATA sd{init_data, init_pitch, 0};
        ComPtr<ID3D11Texture2D> t;
        hr_check(dev->CreateTexture2D(&d, init_data ? &sd : nullptr, &t), "tex11");
        return t;
    };

    auto base_tex = make_tex(kW, kH, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, scene.data(), kW * 8);
    auto out_tex = make_tex(kW, kH, D3D11_BIND_RENDER_TARGET);
    auto compact_tex = make_tex(kCW, kCH, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    auto flow_tex = make_tex(kFW, kFH, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    auto edit_tex = make_tex(kGW, kGH, D3D11_BIND_SHADER_RESOURCE,
                             is_dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT,
                             is_dynamic ? D3D11_CPU_ACCESS_WRITE : 0);
    auto guide_tex = make_tex(kGW, kGH, D3D11_BIND_SHADER_RESOURCE,
                              is_dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT,
                              is_dynamic ? D3D11_CPU_ACCESS_WRITE : 0);

    ComPtr<ID3D11ShaderResourceView> base_srv, compact_srv, flow_srv, edit_srv, guide_srv;
    ComPtr<ID3D11RenderTargetView> out_rtv, compact_rtv, flow_rtv;
    hr_check(dev->CreateShaderResourceView(base_tex.Get(), nullptr, &base_srv), "base_srv");
    hr_check(dev->CreateShaderResourceView(compact_tex.Get(), nullptr, &compact_srv), "compact_srv");
    hr_check(dev->CreateShaderResourceView(flow_tex.Get(), nullptr, &flow_srv), "flow_srv");
    hr_check(dev->CreateShaderResourceView(edit_tex.Get(), nullptr, &edit_srv), "edit_srv");
    hr_check(dev->CreateShaderResourceView(guide_tex.Get(), nullptr, &guide_srv), "guide_srv");
    hr_check(dev->CreateRenderTargetView(out_tex.Get(), nullptr, &out_rtv), "out_rtv");
    hr_check(dev->CreateRenderTargetView(compact_tex.Get(), nullptr, &compact_rtv), "compact_rtv");
    hr_check(dev->CreateRenderTargetView(flow_tex.Get(), nullptr, &flow_rtv), "flow_rtv");

    D3D11_BUFFER_DESC cbd{32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    ComPtr<ID3D11Buffer> cb_s, cb_a, cb_g;
    hr_check(dev->CreateBuffer(&cbd, nullptr, &cb_s), "cb0");
    hr_check(dev->CreateBuffer(&cbd, nullptr, &cb_a), "cb1");
    hr_check(dev->CreateBuffer(&cbd, nullptr, &cb_g), "cb2");

    auto stage_compact = make_tex(kCW, kCH, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
    auto stage_out = make_tex(kW, kH, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);

    D3D11_QUERY_DESC qd_dis{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    D3D11_QUERY_DESC qd_ts{D3D11_QUERY_TIMESTAMP, 0};
    D3D11_QUERY_DESC qd_ev{D3D11_QUERY_EVENT, 0};
    ComPtr<ID3D11Query> q_dis, q_ts[4], q_ev;
    hr_check(dev->CreateQuery(&qd_dis, &q_dis), "q_dis");
    for (int i = 0; i < 4; ++i) hr_check(dev->CreateQuery(&qd_ts, &q_ts[i]), "q_ts");
    hr_check(dev->CreateQuery(&qd_ev, &q_ev), "q_ev");

    auto upload_tex = [&](ID3D11Texture2D* tex, const __fp16* src_p) {
        if (is_dynamic) {
            D3D11_MAPPED_SUBRESOURCE m{};
            hr_check(ctx->Map(tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &m), "map dyn");
            for (int y = 0; y < kGH; ++y) std::memcpy((BYTE*)m.pData + y * m.RowPitch, src_p + size_t(y) * kGW * 4, kGW * 8);
            ctx->Unmap(tex, 0);
        } else {
            ctx->UpdateSubresource(tex, 0, nullptr, src_p, kGW * 8, 0);
        }
    };

    auto draw11 = [&](ID3D11RenderTargetView* target, int action, int w, int h, bool measure_ts,
                      const __fp16* ed, const __fp16* gd, double& cpu_up_us) {
        ID3D11Buffer* cbs[] = {cb_s.Get(), cb_a.Get(), cb_g.Get()};
        Pose pose{0, 0, 1.35f, 1.0f, 0, 0, 1, 2};
        Settings s{kW, kH, w, h, action, 1, 2.0f, 1};
        Dx12Hybrid::GridView gv{320, 192, kGW, kGH, 0, 0, 0, 0};
        if (measure_ts) ctx->Begin(q_dis.Get());
        if (measure_ts) ctx->End(q_ts[0].Get());
        const uint64_t t0 = qpc_now();
        if (ed && gd) {
            upload_tex(edit_tex.Get(), ed);
            upload_tex(guide_tex.Get(), gd);
        }
        cpu_up_us = double(qpc_now() - t0) * 1e6 / double(qpc_hz());
        if (measure_ts) ctx->End(q_ts[1].Get());
        ctx->UpdateSubresource(cb_s.Get(), 0, nullptr, &s, 0, 0);
        ctx->UpdateSubresource(cb_a.Get(), 0, nullptr, &pose, 0, 0);
        ctx->UpdateSubresource(cb_g.Get(), 0, nullptr, &gv, 0, 0);
        ctx->PSSetConstantBuffers(0, 3, cbs);
        ctx->OMSetRenderTargets(1, &target, nullptr);
        D3D11_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
        ctx->RSSetViewports(1, &vp);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs.Get(), nullptr, 0);
        ctx->PSSetShader(ps.Get(), nullptr, 0);
        ID3D11ShaderResourceView* srvs[] = {base_srv.Get(), edit_srv.Get(), guide_srv.Get(),
                                            action == 1 ? nullptr : compact_srv.Get(), nullptr};
        ctx->PSSetShaderResources(0, 5, srvs);
        ctx->Draw(3, 0);
        ID3D11ShaderResourceView* clear[5]{};
        ctx->PSSetShaderResources(0, 5, clear);
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
        if (measure_ts) {
            ctx->End(q_ts[2].Get());
            ctx->End(q_dis.Get());
        }
    };

    // Build proxy first once cleanly
    double d_us = 0;
    draw11(compact_rtv.Get(), 1, kCW, kCH, false, nullptr, nullptr, d_us);
    ctx->CopyResource(stage_compact.Get(), compact_tex.Get());
    ctx->End(q_ev.Get());
    ctx->Flush();
    while (ctx->GetData(q_ev.Get(), nullptr, 0, 0) != S_OK) Sleep(0);
    std::vector<__fp16> guides_cpu(size_t(kGW) * kGH * 4);
    {
        D3D11_MAPPED_SUBRESOURCE m{};
        hr_check(ctx->Map(stage_compact.Get(), 0, D3D11_MAP_READ, 0, &m), "map guide");
        for (int y = 0; y < kGH; ++y)
            std::memcpy(guides_cpu.data() + size_t(y) * kGW * 4, (const BYTE*)m.pData + (192 + y) * m.RowPitch, kGW * 8);
        ctx->Unmap(stage_compact.Get(), 0);
    }

    Dx12ArmResult res{};
    res.hz = qpc_hz();

    // Parity: zero-edit identity + compare dynamic upload vs default UpdateSubresource
    draw11(out_rtv.Get(), 7, kW, kH, false, zero_edits.data(), guides_cpu.data(), d_us);
    ctx->CopyResource(stage_out.Get(), out_tex.Get());
    ctx->Flush();
    {
        D3D11_MAPPED_SUBRESOURCE m{};
        hr_check(ctx->Map(stage_out.Get(), 0, D3D11_MAP_READ, 0, &m), "map zero");
        for (int y = 0; y < kH; ++y) {
            const auto* row = (const __fp16*)((const BYTE*)m.pData + size_t(y) * m.RowPitch);
            for (int x = 0; x < kW * 4; ++x) {
                if ((x & 3) != 3 && row[x] != scene[size_t(y) * kW * 4 + x]) ++res.zero_edit_identity_diffs;
            }
        }
        ctx->Unmap(stage_out.Get(), 0);
    }

    if (is_dynamic) {
        // Check pixel equivalence vs UPDATE_SUBRESOURCE on non-zero edit
        auto ref_edit = make_tex(kGW, kGH, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, nonzero_edits.data(), kGW * 8);
        auto ref_guide = make_tex(kGW, kGH, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, guides_cpu.data(), kGW * 8);
        ComPtr<ID3D11ShaderResourceView> re_srv, rg_srv;
        hr_check(dev->CreateShaderResourceView(ref_edit.Get(), nullptr, &re_srv), "re_srv");
        hr_check(dev->CreateShaderResourceView(ref_guide.Get(), nullptr, &rg_srv), "rg_srv");
        // Draw dyn first
        draw11(out_rtv.Get(), 7, kW, kH, false, nonzero_edits.data(), guides_cpu.data(), d_us);
        ctx->CopyResource(stage_out.Get(), out_tex.Get());
        std::vector<__fp16> dyn_out(size_t(kW) * kH * 4);
        D3D11_MAPPED_SUBRESOURCE m{};
        hr_check(ctx->Map(stage_out.Get(), 0, D3D11_MAP_READ, 0, &m), "map dyn out");
        for (int y = 0; y < kH; ++y) std::memcpy(dyn_out.data() + size_t(y) * kW * 4, (const BYTE*)m.pData + size_t(y) * m.RowPitch, kW * 8);
        ctx->Unmap(stage_out.Get(), 0);
        // Swap SRVs to default reference and draw again
        edit_srv = re_srv;
        guide_srv = rg_srv;
        draw11(out_rtv.Get(), 7, kW, kH, false, nullptr, nullptr, d_us);
        ctx->CopyResource(stage_out.Get(), out_tex.Get());
        hr_check(ctx->Map(stage_out.Get(), 0, D3D11_MAP_READ, 0, &m), "map ref out");
        for (int y = 0; y < kH; ++y) {
            const auto* rrow = (const __fp16*)((const BYTE*)m.pData + size_t(y) * m.RowPitch);
            for (int x = 0; x < kW * 4; ++x) {
                if ((x & 3) != 3 && rrow[x] != dyn_out[size_t(y) * kW * 4 + x]) {
                    res.reconstruct_max_abs_err = std::max(res.reconstruct_max_abs_err,
                                                           std::abs(double(rrow[x]) - double(dyn_out[size_t(y) * kW * 4 + x])));
                }
            }
        }
        ctx->Unmap(stage_out.Get(), 0);
        // Restore dynamic SRVs
        hr_check(dev->CreateShaderResourceView(edit_tex.Get(), nullptr, &edit_srv), "edit_srv");
        hr_check(dev->CreateShaderResourceView(guide_tex.Get(), nullptr, &guide_srv), "guide_srv");
    }

    std::vector<double> v_up, v_rec, v_tot, v_pack;
    v_up.reserve(iters);
    v_rec.reserve(iters);
    v_tot.reserve(iters);
    v_pack.reserve(iters);

    std::vector<__fp16> cur_edit = nonzero_edits;
    for (int f = 0; f < warmup; ++f) {
        draw11(out_rtv.Get(), 7, kW, kH, false, cur_edit.data(), guides_cpu.data(), d_us);
        ctx->End(q_ev.Get());
        ctx->Flush();
        while (ctx->GetData(q_ev.Get(), nullptr, 0, 0) != S_OK) Sleep(0);
    }

    res.start_qpc = qpc_now();
    for (int f = 0; f < iters; ++f) {
        cur_edit[0] = __fp16(0.05f + 0.001f * float(f % 10));
        double pack_us = 0;
        draw11(out_rtv.Get(), 7, kW, kH, true, cur_edit.data(), guides_cpu.data(), pack_us);
        ctx->End(q_ev.Get());
        ctx->Flush();
        while (ctx->GetData(q_ev.Get(), nullptr, 0, 0) != S_OK) Sleep(0);
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dis{};
        UINT64 t0 = 0, t1 = 0, t2 = 0;
        while (ctx->GetData(q_dis.Get(), &dis, sizeof(dis), 0) != S_OK) Sleep(0);
        while (ctx->GetData(q_ts[0].Get(), &t0, sizeof(t0), 0) != S_OK) Sleep(0);
        while (ctx->GetData(q_ts[1].Get(), &t1, sizeof(t1), 0) != S_OK) Sleep(0);
        while (ctx->GetData(q_ts[2].Get(), &t2, sizeof(t2), 0) != S_OK) Sleep(0);
        if (!dis.Disjoint && dis.Frequency) {
            double up_ms = double(t1 - t0) * 1000.0 / double(dis.Frequency);
            double rec_ms = double(t2 - t1) * 1000.0 / double(dis.Frequency);
            v_up.push_back(up_ms);
            v_rec.push_back(rec_ms);
            v_tot.push_back(up_ms + rec_ms);
        }
        v_pack.push_back(pack_us);
    }
    res.end_qpc = qpc_now();
    res.upload_ms = summarize(v_up);
    res.reconstruct_ms = summarize(v_rec);
    res.total_gpu_ms = summarize(v_tot);
    res.pack_upload_us = summarize(v_pack);
    return res;
}

static std::vector<BYTE> make_sdr_scene() {
    std::vector<BYTE> img(size_t(kW) * kH * 4);
    for (int y = 0; y < kH; ++y) {
        for (int x = 0; x < kW; ++x) {
            float v = 0.08f + 0.65f * (0.5f + 0.5f * std::sin(x * 0.031f + y * 0.017f)) *
                                  (0.5f + 0.5f * std::cos(x * 0.013f - y * 0.029f));
            if ((x % 47 < 3) || (y % 37 < 2)) v += 0.25f;
            float r = std::clamp(v, 0.0f, 1.0f);
            float g = std::clamp(0.88f * v + 0.06f * std::sin(float(x) * 0.05f), 0.0f, 1.0f);
            float b = std::clamp(0.76f * v + 0.05f * std::cos(float(y) * 0.07f), 0.0f, 1.0f);
            if (is_bench_hud_letter(x, y)) r = g = b = 0.96f;
            size_t o = (size_t(y) * kW + x) * 4;
            img[o + 0] = BYTE(std::lround(b * 255.0f));
            img[o + 1] = BYTE(std::lround(g * 255.0f));
            img[o + 2] = BYTE(std::lround(r * 255.0f));
            img[o + 3] = 255;
        }
    }
    return img;
}

static std::vector<BYTE> readback_tex_fmt(ID3D12Device* dev, ID3D12CommandQueue* queue,
                                          ID3D12GraphicsCommandList* cmd, ID3D12CommandAllocator* alloc,
                                          ID3D12Fence* fence, UINT64& serial,
                                          ID3D12Resource* tex, D3D12_RESOURCE_STATES initial_state,
                                          DXGI_FORMAT fmt, UINT w, UINT h) {
    const UINT bpp = (fmt == Dx12Hybrid::kGridFmt) ? 8u : 4u;
    const UINT pitch = (w * bpp + 255u) & ~255u;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = uint64_t(pitch) * h;
    d.Height = d.DepthOrArraySize = d.MipLevels = d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> rb;
    hr_check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST,
                                          nullptr, IID_PPV_ARGS(&rb)),
             "m2 rb");
    hr_check(alloc->Reset(), "m2 rb alloc");
    hr_check(cmd->Reset(alloc, nullptr), "m2 rb cmd");
    if (initial_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {tex, 0, initial_state, D3D12_RESOURCE_STATE_COPY_SOURCE};
        cmd->ResourceBarrier(1, &b);
    }
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = tex;
    dst.pResource = rb.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = {0, {fmt, w, h, 1, pitch}};
    cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    if (initial_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {tex, 0, D3D12_RESOURCE_STATE_COPY_SOURCE, initial_state};
        cmd->ResourceBarrier(1, &b);
    }
    hr_check(cmd->Close(), "m2 rb close");
    ID3D12CommandList* lists[] = {cmd};
    queue->ExecuteCommandLists(1, lists);
    hr_check(queue->Signal(fence, ++serial), "m2 rb sig");
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    hr_check(fence->SetEventOnCompletion(serial, ev), "m2 rb ev");
    WaitForSingleObject(ev, 5000);
    CloseHandle(ev);
    BYTE* mapped = nullptr;
    hr_check(rb->Map(0, nullptr, reinterpret_cast<void**>(&mapped)), "m2 rb map");
    std::vector<BYTE> out(size_t(w) * h * bpp);
    for (UINT y = 0; y < h; ++y) std::memcpy(out.data() + size_t(y) * w * bpp, mapped + size_t(y) * pitch, w * bpp);
    rb->Unmap(0, nullptr);
    return out;
}

static Json verify_m2_case(const std::string& label, UINT g1w, UINT g1h, UINT g2w, UINT g2h, DXGI_FORMAT fmt,
                           const std::vector<__fp16>& hdr_scene, const std::vector<BYTE>& sdr_scene,
                           returnal_fast::ThreadPool& pool, int warmup, int iters) {
    const bool is_hdr = (fmt == Dx12Hybrid::kGridFmt);
    const UINT bpp = is_hdr ? 8u : 4u;
    const BYTE* src_bytes = is_hdr ? reinterpret_cast<const BYTE*>(hdr_scene.data()) : sdr_scene.data();

    ComPtr<ID3D11Device> d11;
    ComPtr<ID3D11DeviceContext> ctx11;
    ComPtr<ID3D12CommandQueue> direct_queue;
    Dx12Hybrid::create_capture(d11, ctx11, direct_queue);
    ComPtr<IDXGIDevice> dx;
    hr_check(d11.As(&dx), "m2 dxgi");
    ComPtr<IDXGIAdapter> adapter;
    hr_check(dx->GetAdapter(&adapter), "m2 adapter");

    const std::string base_src = build_shader_source("baseline");
    auto vs_b = compile_shader(base_src, "vs", "vs_5_0", true);
    auto ps_b = compile_shader(base_src, "ps", "ps_5_0", true);
    auto cs_b = compile_shader(base_src, "csProxy", "cs_5_0", true);
    hexen::ProxyRouter::Stats router_stats;
    Dx12Hybrid gpu(adapter.Get(), d11.Get(), ctx11.Get(), kW, kH, vs_b.Get(), ps_b.Get(), direct_queue.Get(),
                   false, false, cs_b.Get(), &router_stats, nullptr, g1w, g1h, g2w, g2h, fmt);

    D3D11_TEXTURE2D_DESC td{UINT(kW), UINT(kH), 1, 1, fmt, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    D3D11_SUBRESOURCE_DATA sd{src_bytes, UINT(kW * bpp), 0};
    ComPtr<ID3D11Texture2D> src_tex;
    hr_check(d11->CreateTexture2D(&td, &sd, &src_tex), "m2 src_tex");

    auto rt_tex = gpu.texture(kW, kH, false, true, false, false, fmt);
    ComPtr<ID3D12DescriptorHeap> rt_heap;
    D3D12_DESCRIPTOR_HEAP_DESC rt_hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    hr_check(gpu.dev->CreateDescriptorHeap(&rt_hd, IID_PPV_ARGS(&rt_heap)), "m2 rtv heap");
    gpu.dev->CreateRenderTargetView(rt_tex.Get(), nullptr, rt_heap->GetCPUDescriptorHandleForHeapStart());

    UINT64 direct_hz = 0, compute_hz = 0;
    hr_check(gpu.queue->GetTimestampFrequency(&direct_hz), "m2 dhz");
    hr_check(gpu.compute->GetTimestampFrequency(&compute_hz), "m2 chz");
    constexpr UINT kSlots = Dx12Hybrid::slots;
    ComPtr<ID3D12QueryHeap> d_qh, c_qh;
    D3D12_QUERY_HEAP_DESC qhd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kSlots * 6, 0};
    hr_check(gpu.dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&d_qh)), "m2 dqh");
    qhd.Count = kSlots * 2;
    hr_check(gpu.dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&c_qh)), "m2 cqh");
    BYTE *d_ts_p = nullptr, *c_ts_p = nullptr;
    auto d_ts_b = gpu.buffer(kSlots * 6 * sizeof(UINT64), false, &d_ts_p);
    auto c_ts_b = gpu.buffer(kSlots * 2 * sizeof(UINT64), false, &c_ts_p);
    const auto *d_ts = reinterpret_cast<const UINT64*>(d_ts_p);
    const auto *c_ts = reinterpret_cast<const UINT64*>(c_ts_p);

    // CPU NEON reference proxy & edits
    using Engine = universal_teacher::UniversalTeacherEngine;
    std::vector<float> cpu_p1, cpu_p2;
    std::optional<Engine> eng1;
    if (g1w > 0 && g1h > 0) {
        eng1.emplace(Engine::CompositorCanvasTag{}, int(g1w), int(g1h));
        eng1->configure(kW, kH);
    }
    Engine eng2(Engine::CompositorCanvasTag{}, int(g2w), int(g2h));
    eng2.configure(kW, kH);
    if (is_hdr) {
        if (eng1) eng1->downsample_proxy_pair_rgba16f(src_bytes, kW * 8, cpu_p1, eng2, cpu_p2, 0.5f, pool);
        else eng2.downsample_proxy_rgba16f(src_bytes, kW * 8, cpu_p2, 0.5f, pool);
    } else {
        if (eng1) eng1->downsample_proxy_pair(src_bytes, kW * 4, cpu_p1, eng2, cpu_p2, pool);
        else eng2.downsample_proxy(src_bytes, kW * 4, cpu_p2, pool);
    }

    const size_t n_grid = size_t(g2w) * g2h;
    std::vector<float> edit_f(n_grid * 3);
    for (UINT y = 0; y < g2h; ++y)
        for (UINT x = 0; x < g2w; ++x) {
            size_t o = (size_t(y) * g2w + x) * 3;
            edit_f[o + 0] = 0.14f * std::sin(x * 0.21f + y * 0.13f);
            edit_f[o + 1] = -0.11f * std::cos(x * 0.17f - y * 0.19f);
            edit_f[o + 2] = 0.12f * std::sin(x * 0.09f - y * 0.23f);
        }

    overlay_extras::ImageTuning tuned_cfg{125, 115, 85, 50};
    auto pack_grids = [&](overlay_extras::ImageTuning t, std::vector<__fp16>& ed_16, std::vector<__fp16>& gd_16) {
        ed_16.resize(n_grid * 4);
        gd_16.resize(n_grid * 4);
        std::vector<float> scratch;
        if (t.active()) scratch.resize(size_t(g2w) * 4 + 32);
        for (UINT y = 0; y < g2h; ++y) {
            const float* g = cpu_p2.data() + size_t(y) * g2w * 3;
            const float* e = edit_f.data() + size_t(y) * g2w * 3;
            if (t.active()) {
                Engine::tune_edit_row(edit_f.data(), g, nullptr, int(g2w), int(g2h), int(y), t, scratch.data());
                e = scratch.data();
            }
            for (UINT x = 0; x < g2w; ++x) {
                size_t si3 = size_t(x) * 3;
                size_t di4 = (size_t(y) * g2w + x) * 4;
                for (int k = 0; k < 3; ++k) {
                    ed_16[di4 + k] = __fp16(e[si3 + k]);
                    gd_16[di4 + k] = __fp16(g[si3 + k]);
                }
                ed_16[di4 + 3] = __fp16(0.0f);
                gd_16[di4 + 3] = __fp16(1.0f);
            }
        }
    };
    std::vector<__fp16> ed_plain, gd_plain, ed_tuned, gd_tuned;
    pack_grids({}, ed_plain, gd_plain);
    pack_grids(tuned_cfg, ed_tuned, gd_tuned);

    auto run_one = [&](const std::vector<__fp16>& ed, const std::vector<__fp16>& gd,
                       bool async_cs, bool record_ts, int split_mode, int split_x) -> UINT {
        gpu.router.state = async_cs ? hexen::ProxyRouter::State::Compute : hexen::ProxyRouter::State::Graphics;
        Dx12Hybrid::Lease lease;
        while (!gpu.begin(src_tex.Get(), 0, 0, &lease)) Sleep(0);
        UINT i = UINT(gpu.pending);
        auto& s = gpu.ring[i];
        Settings prm{kW, kH, int(gpu.compact_w), int(gpu.compact_h), 1, is_hdr ? 1 : 0, is_hdr ? 2.0f : 1.0f, 1};
        Pose pose{0.0f, 0.0f, 1.35f, 1.0f, 0, 0, 1, 2};
        auto gv = gpu.grid_view(split_x, split_mode);

        if (async_cs) {
            auto* ccmd = s.compute_list.Get();
            hr_check(s.compute_alloc->Reset(), "m2 cs alloc");
            hr_check(ccmd->Reset(s.compute_alloc.Get(), gpu.compute_pso.Get()), "m2 cs list");
            ccmd->SetComputeRootSignature(gpu.compute_root.Get());
            ID3D12DescriptorHeap* heaps[] = {gpu.srv.Get()};
            ccmd->SetDescriptorHeaps(1, heaps);
            ccmd->SetComputeRoot32BitConstants(0, 8, &prm, 0);
            ccmd->SetComputeRoot32BitConstants(1, 8, &pose, 0);
            ccmd->SetComputeRoot32BitConstants(2, 8, &gv, 0);
            auto t0 = gpu.srv->GetGPUDescriptorHandleForHeapStart();
            t0.ptr += gpu.si * 15 * i;
            auto t1 = gpu.srv->GetGPUDescriptorHandleForHeapStart();
            t1.ptr += gpu.si * (15 * kSlots + 2 * i);
            ccmd->SetComputeRootDescriptorTable(3, t0);
            ccmd->SetComputeRootDescriptorTable(4, t1);
            if (record_ts) ccmd->EndQuery(c_qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * i);
            D3D12_RESOURCE_BARRIER b1{};
            b1.Transition = {s.compact.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            ccmd->ResourceBarrier(1, &b1);
            ccmd->Dispatch((gpu.compact_w + 7) / 8, (gpu.compact_h + 7) / 8, 1);
            b1.Transition = {s.compact.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
            ccmd->ResourceBarrier(1, &b1);
            auto from = Dx12Hybrid::location(s.compact.Get()),
                 to = Dx12Hybrid::location(s.read.Get(), gpu.compact_w, gpu.compact_h, gpu.compact_pitch);
            ccmd->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            b1.Transition = {s.compact.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON};
            ccmd->ResourceBarrier(1, &b1);
            if (record_ts) {
                ccmd->EndQuery(c_qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * i + 1);
                ccmd->ResolveQueryData(c_qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * i, 2,
                                       c_ts_b.Get(), 2 * i * sizeof(UINT64));
            }
            hr_check(ccmd->Close(), "m2 cs close");
            ID3D12CommandList* clists[] = {ccmd};
            gpu.compute->ExecuteCommandLists(1, clists);
            hr_check(gpu.compute->Signal(gpu.proxy_done.Get(), gpu.serial), "m2 cs sig");
            s.proxy = gpu.serial;
            hr_check(gpu.queue->Wait(gpu.proxy_done.Get(), gpu.serial), "m2 join");
            ++gpu.serial;
        }

        hr_check(s.allocator->Reset(), "m2 dir alloc");
        auto* cmd = s.list.Get();
        hr_check(cmd->Reset(s.allocator.Get(), gpu.pso.Get()), "m2 dir list");
        cmd->SetGraphicsRootSignature(gpu.root.Get());
        ID3D12DescriptorHeap* heaps[] = {gpu.srv.Get()};
        cmd->SetDescriptorHeaps(1, heaps);
        cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        constexpr auto common = D3D12_RESOURCE_STATE_COMMON;
        constexpr auto rt = D3D12_RESOURCE_STATE_RENDER_TARGET;
        constexpr auto copy = D3D12_RESOURCE_STATE_COPY_SOURCE;
        const UINT qbase = 6 * i;

        auto draw_pass = [&](UINT pass, D3D12_CPU_DESCRIPTOR_HANDLE rt_h, int w, int h, int action) {
            Settings dp{kW, kH, w, h, action, is_hdr ? 1 : 0, is_hdr ? 2.0f : 1.0f, 1};
            D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
            D3D12_RECT sc{0, 0, w, h};
            cmd->RSSetViewports(1, &vp);
            cmd->RSSetScissorRects(1, &sc);
            cmd->OMSetRenderTargets(1, &rt_h, FALSE, nullptr);
            auto tab = gpu.srv->GetGPUDescriptorHandleForHeapStart();
            tab.ptr += gpu.si * (15 * i + 5 * pass);
            cmd->SetGraphicsRoot32BitConstants(0, 8, &dp, 0);
            cmd->SetGraphicsRoot32BitConstants(1, 8, &pose, 0);
            cmd->SetGraphicsRoot32BitConstants(2, 8, &gv, 0);
            cmd->SetGraphicsRootDescriptorTable(3, tab);
            cmd->DrawInstanced(3, 1, 0, 0);
        };

        if (!async_cs) {
            if (record_ts) cmd->EndQuery(d_qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qbase + 0);
            Dx12Hybrid::barrier(s, s.compact.Get(), common, rt);
            draw_pass(0, gpu.target(3 * i), int(gpu.compact_w), int(gpu.compact_h), 1);
            Dx12Hybrid::barrier(s, s.compact.Get(), rt, copy);
            auto src_l = Dx12Hybrid::location(s.compact.Get()),
                 dst_l = Dx12Hybrid::location(s.read.Get(), gpu.compact_w, gpu.compact_h, gpu.compact_pitch);
            cmd->CopyTextureRegion(&dst_l, 0, 0, 0, &src_l, nullptr);
            Dx12Hybrid::barrier(s, s.compact.Get(), copy, common);
            if (record_ts) cmd->EndQuery(d_qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qbase + 1);
            s.proxy = gpu.serial;
        }

        if (record_ts) cmd->EndQuery(d_qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qbase + 2);
        auto up = [&](ID3D12Resource* target, const std::vector<__fp16>& data, UINT off) {
            gpu.write_upload_grid(s.write + off, data.data());
            Dx12Hybrid::barrier(s, target, common, D3D12_RESOURCE_STATE_COPY_DEST);
            auto a = Dx12Hybrid::location(s.upload.Get(), gpu.grid2_w, gpu.grid2_h, gpu.grid_pitch, off),
                 b = Dx12Hybrid::location(target);
            cmd->CopyTextureRegion(&b, 0, 0, 0, &a, nullptr);
            Dx12Hybrid::barrier(s, target, D3D12_RESOURCE_STATE_COPY_DEST, common);
        };
        up(s.edit.Get(), ed, 0);
        up(s.guide.Get(), gd, gpu.grid_bytes);
        if (record_ts) cmd->EndQuery(d_qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qbase + 3);

        if (gpu.output_pso.Get() != gpu.pso.Get()) cmd->SetPipelineState(gpu.output_pso.Get());
        if (record_ts) cmd->EndQuery(d_qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qbase + 4);
        draw_pass(2, rt_heap->GetCPUDescriptorHandleForHeapStart(), kW, kH, 7);
        if (record_ts) {
            cmd->EndQuery(d_qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qbase + 5);
            cmd->ResolveQueryData(d_qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qbase, 6,
                                  d_ts_b.Get(), qbase * sizeof(UINT64));
        }

        hr_check(cmd->Close(), "m2 dir close");
        ID3D12CommandList* lists[] = {cmd};
        gpu.queue->ExecuteCommandLists(1, lists);
        hr_check(gpu.queue->Signal(gpu.completed.Get(), gpu.serial), "m2 dir sig");
        s.done = gpu.serial;
        hr_check(lease.release(), "m2 lease");
        while (gpu.retired() < gpu.serial) Sleep(0);
        gpu.pending = -1;
        return i;
    };

    // 1. Proxy parity (GPU vs CPU NEON downsample_proxy*)
    UINT pslot = run_one(ed_plain, gd_plain, false, false, 0, 0);
    double proxy_max_err = 0.0, proxy_mean_err = 0.0;
    size_t proxy_n = 0;
    for (UINT y = 0; y < gpu.compact_h; ++y) {
        bool is_p1 = (gpu.grid1_h > 0 && y < gpu.grid1_h);
        UINT gw = is_p1 ? gpu.grid1_w : gpu.grid2_w;
        const auto* ref = is_p1 ? cpu_p1.data() + size_t(y) * gw * 3 : cpu_p2.data() + size_t(y - gpu.grid1_h) * gw * 3;
        const auto* row = reinterpret_cast<const __fp16*>(gpu.ring[pslot].mapped + size_t(y) * gpu.compact_pitch);
        for (UINT x = 0; x < gw; ++x) {
            for (int k = 0; k < 3; ++k) {
                double e = std::abs(double(row[x * 4 + k]) - double(ref[x * 3 + k]));
                proxy_max_err = std::max(proxy_max_err, e);
                proxy_mean_err += e;
                ++proxy_n;
            }
        }
    }
    proxy_mean_err /= std::max<size_t>(1, proxy_n);

    // 2. Compare full 2880x1800 CPU NEON vs GPU outputs for Plain+HUD, ImageTuning, and Split Wipe 1 & 4
    auto compare_cpu_gpu = [&](const std::vector<__fp16>& ed, const std::vector<__fp16>& gd,
                               overlay_extras::ImageTuning t, int split_mode, int split_x) -> Json {
        UINT slot = run_one(ed, gd, false, false, split_mode, split_x);
        (void)slot;
        auto gpu_bytes = readback_tex_fmt(gpu.dev.Get(), gpu.queue.Get(), gpu.ring[0].list.Get(),
                                          gpu.ring[0].allocator.Get(), gpu.completed.Get(), gpu.serial,
                                          rt_tex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, fmt, kW, kH);
        std::vector<BYTE> cpu_bytes(size_t(kW) * kH * bpp);
        overlay_extras::OverlayPostView pv{};
        pv.hud_guard = true;
        pv.surface_lock = 1;
        pv.image = t;
        pv.split_mode = split_mode;
        pv.split_x = split_x;
        if (is_hdr) {
            eng2.compose_edit_rgba16f(edit_f, cpu_p2, src_bytes, kW * 8, cpu_bytes.data(), kW * 8,
                                      255.0f, 1.35f, true, 0, 0, hexen_hdr::HdrSurfaceParams::from_nits(160.0f),
                                      pool, split_x, &pv, true);
            double mx = 0.0, sm = 0.0;
            size_t n = 0, raw_diffs = 0, div_diffs = 0;
            for (int y = 0; y < kH; ++y) {
                const auto* g16 = reinterpret_cast<const __fp16*>(gpu_bytes.data()) + size_t(y) * kW * 4;
                const auto* c16 = reinterpret_cast<const __fp16*>(cpu_bytes.data()) + size_t(y) * kW * 4;
                const auto* s16 = hdr_scene.data() + size_t(y) * kW * 4;
                for (int x = 0; x < kW; ++x) {
                    if (split_mode > 0 && split_x > 0) {
                        if (x < split_x - 1) {
                            for (int k = 0; k < 3; ++k) if (g16[x * 4 + k] != s16[x * 4 + k]) ++raw_diffs;
                        } else if (x == split_x - 1 || x == split_x) {
                            for (int k = 0; k < 3; ++k)
                                if (std::abs(float(g16[x * 4 + k]) - float(c16[x * 4 + k])) > 0.004f) ++div_diffs;
                        }
                    }
                    for (int k = 0; k < 3; ++k) {
                        double e = std::abs(double(g16[x * 4 + k]) - double(c16[x * 4 + k]));
                        mx = std::max(mx, e);
                        sm += e;
                        ++n;
                    }
                }
            }
            return {{"max_abs_err", mx}, {"mean_abs_err", sm / n},
                    {"split_raw_diffs", raw_diffs}, {"split_div_diffs", div_diffs}};
        } else {
            eng2.compose_edit(edit_f, cpu_p2, src_bytes, kW * 4, cpu_bytes.data(), kW * 4,
                              255.0f, 1.35f, true, 0, 0, pool, split_x, &pv, true);
            int mx_u8 = 0;
            double sm_u8 = 0.0;
            size_t exact = 0, w1 = 0, w2 = 0, n = 0, raw_diffs = 0, div_diffs = 0;
            for (int y = 0; y < kH; ++y) {
                const BYTE* g8 = gpu_bytes.data() + size_t(y) * kW * 4;
                const BYTE* c8 = cpu_bytes.data() + size_t(y) * kW * 4;
                const BYTE* s8 = sdr_scene.data() + size_t(y) * kW * 4;
                for (int x = 0; x < kW; ++x) {
                    if (split_mode > 0 && split_x > 0) {
                        if (x < split_x - 1) {
                            for (int k = 0; k < 3; ++k) if (g8[x * 4 + k] != s8[x * 4 + k]) ++raw_diffs;
                        } else if (x == split_x - 1 || x == split_x) {
                            for (int k = 0; k < 3; ++k) if (g8[x * 4 + k] != c8[x * 4 + k]) ++div_diffs;
                        }
                    }
                    for (int k = 0; k < 3; ++k) {
                        int d = std::abs(int(g8[x * 4 + k]) - int(c8[x * 4 + k]));
                        mx_u8 = std::max(mx_u8, d);
                        sm_u8 += d;
                        exact += (d == 0);
                        w1 += (d <= 1);
                        w2 += (d <= 2);
                        ++n;
                    }
                }
            }
            return {{"max_u8_diff", mx_u8}, {"mean_u8_diff", sm_u8 / n},
                    {"exact_pct", 100.0 * exact / n}, {"within_1lsb_pct", 100.0 * w1 / n},
                    {"within_2lsb_pct", 100.0 * w2 / n},
                    {"split_raw_diffs", raw_diffs}, {"split_div_diffs", div_diffs}};
        }
    };

    auto par_plain = compare_cpu_gpu(ed_plain, gd_plain, {}, 0, 0);
    auto par_tuned = compare_cpu_gpu(ed_tuned, gd_tuned, tuned_cfg, 0, 0);
    auto par_split1 = compare_cpu_gpu(ed_plain, gd_plain, {}, 1, kW / 2);
    auto par_split4 = compare_cpu_gpu(ed_plain, gd_plain, {}, 4, 911);

    // 3. Measure 2880x1800 GPU & CPU timings
    for (int f = 0; f < warmup; ++f) run_one(ed_plain, gd_plain, (f % 2) == 1, false, 0, 0);
    std::vector<double> v_gfx, v_cs, v_up, v_rec, v_tot, v_unpack;
    std::vector<float> p1_u(g1w * g1h * 3), p2_u(n_grid * 3);
    for (int f = 0; f < iters; ++f) {
        const bool async_cs = (f % 2) == 1;
        UINT slot = run_one(ed_plain, gd_plain, async_cs, true, 0, 0);
        const uint64_t u0 = qpc_now();
        for (UINT y = 0; y < gpu.compact_h; ++y) {
            bool is_p1 = (gpu.grid1_h > 0 && y < gpu.grid1_h);
            int w = int(is_p1 ? gpu.grid1_w : gpu.grid2_w);
            const auto* p = reinterpret_cast<const __fp16*>(gpu.ring[slot].mapped + size_t(y) * gpu.compact_pitch);
            float* q = is_p1 ? p1_u.data() + size_t(y) * w * 3 : p2_u.data() + size_t(y - gpu.grid1_h) * w * 3;
#if defined(__ARM_NEON) || defined(__aarch64__)
            for (int x = 0; x < w; x += 8) {
                auto v = vld4q_f16(p + 4 * x);
                for (int half = 0; half < 2; ++half) {
                    float32x4x3_t rgb;
                    for (int k = 0; k < 3; ++k)
                        rgb.val[k] = vcvt_f32_f16(half ? vget_high_f16(v.val[k]) : vget_low_f16(v.val[k]));
                    vst3q_f32(q + 3 * x + half * 12, rgb);
                }
            }
#endif
        }
        v_unpack.push_back(double(qpc_now() - u0) * 1e6 / double(qpc_hz()));
        const UINT q = 6 * slot;
        auto dms = [&](UINT a, UINT b) { return double(d_ts[q + b] - d_ts[q + a]) * 1000.0 / double(direct_hz); };
        double p_t = async_cs ? double(c_ts[2 * slot + 1] - c_ts[2 * slot]) * 1000.0 / double(compute_hz) : dms(0, 1);
        double up_t = dms(2, 3), rec_t = dms(4, 5);
        if (async_cs) v_cs.push_back(p_t);
        else v_gfx.push_back(p_t);
        v_up.push_back(up_t);
        v_rec.push_back(rec_t);
        v_tot.push_back(p_t + up_t + rec_t);
    }

    return {
        {"label", label},
        {"grids", {g1w, g1h, g2w, g2h}},
        {"format", is_hdr ? "RGBA16F" : "BGRA8"},
        {"compact_readback_bytes", uint64_t(gpu.compact_pitch) * gpu.compact_h},
        {"proxy_parity", {{"max_abs_err", proxy_max_err}, {"mean_abs_err", proxy_mean_err}}},
        {"parity", {
            {"plain_hud", par_plain},
            {"image_tuning", par_tuned},
            {"split_1_50pct", par_split1},
            {"split_4_cursor", par_split4},
        }},
        {"timings", {
            {"proxy_gfx_ms", stats_json(summarize(v_gfx))},
            {"proxy_compute_ms", stats_json(summarize(v_cs))},
            {"upload_ms", stats_json(summarize(v_up))},
            {"reconstruct_ms", stats_json(summarize(v_rec))},
            {"total_gpu_ms", stats_json(summarize(v_tot))},
            {"poll_unpack_us", stats_json(summarize(v_unpack))},
        }},
    };
}

} // namespace

int main(int argc, char** argv) try {
    std::string arm = "baseline";
    bool caps_only = false;
    bool verify_m2 = false;
    int warmup = 15, iters = 60;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--caps") caps_only = true;
        else if (a == "--verify-m2") verify_m2 = true;
        else if (a == "--arm" && i + 1 < argc) arm = argv[++i];
        else if (a == "--warmup" && i + 1 < argc) warmup = std::max(1, std::atoi(argv[++i]));
        else if (a == "--iters" && i + 1 < argc) iters = std::max(5, std::atoi(argv[++i]));
        else throw std::runtime_error("Unknown arg: " + a);
    }
    Json caps = query_capabilities();
    if (caps_only) {
        std::cout << caps.dump(2) << "\n";
        return 0;
    }

    auto scene = make_hdr_scene();
    if (verify_m2) {
        auto sdr = make_sdr_scene();
        returnal_fast::ThreadPool pool(4);
        Json cases = Json::array();
        cases.push_back(verify_m2_case("2x_320_384_hdr", 320, 192, 384, 224, Dx12Hybrid::kGridFmt, scene, sdr, pool, warmup, iters));
        cases.push_back(verify_m2_case("1x_448_hdr", 0, 0, 448, 256, Dx12Hybrid::kGridFmt, scene, sdr, pool, warmup, iters));
        cases.push_back(verify_m2_case("1x_384_sdr", 0, 0, 384, 224, DXGI_FORMAT_B8G8R8A8_UNORM, scene, sdr, pool, warmup, iters));
        cases.push_back(verify_m2_case("2x_320_384_sdr", 320, 192, 384, 224, DXGI_FORMAT_B8G8R8A8_UNORM, scene, sdr, pool, warmup, iters));
        std::cout << Json{{"resolution", {kW, kH}}, {"caps", caps}, {"cases", cases}}.dump(2) << "\n";
        return 0;
    }
    auto zero_ed = make_edits(true);
    auto nz_ed = make_edits(false);

    Dx12ArmResult r = (arm == "dx11_baseline" || arm == "dx11_dynamic")
        ? run_dx11_arm(arm, warmup, iters, scene, zero_ed, nz_ed)
        : run_dx12_arm(arm, warmup, iters, scene, zero_ed, nz_ed);

    Json out = {
        {"arm", arm},
        {"resolution", {kW, kH}},
        {"caps", caps},
        {"start", r.start_qpc},
        {"end", r.end_qpc},
        {"hz", r.hz},
        {"metrics", {
            {"proxy_gfx_ms", stats_json(r.proxy_gfx_ms)},
            {"proxy_compute_ms", stats_json(r.proxy_compute_ms)},
            {"upload_ms", stats_json(r.upload_ms)},
            {"refine_motion_ms", stats_json(r.refine_ms)},
            {"reconstruct_ms", stats_json(r.reconstruct_ms)},
            {"total_gpu_ms", stats_json(r.total_gpu_ms)},
            {"poll_unpack_us", stats_json(r.poll_unpack_us)},
            {"pack_upload_us", stats_json(r.pack_upload_us)},
            {"uploads_skipped_pct", r.uploads_skipped_pct},
        }},
        {"parity", {
            {"zero_edit_identity_diffs", r.zero_edit_identity_diffs},
            {"nonfinite_count", r.nonfinite_count},
            {"reconstruct_max_abs_err", r.reconstruct_max_abs_err},
            {"reconstruct_mean_abs_err", r.reconstruct_mean_abs_err},
            {"flow_exact_match_pct", r.flow_exact_match_pct},
            {"flow_max_abs_err", r.flow_max_abs_err},
            {"readback_diff_bytes", r.readback_diff_bytes},
        }},
    };
    std::cout << out.dump(2) << "\n";
    return 0;
} catch (const std::exception& ex) {
    std::cerr << ex.what() << "\n";
    return 1;
}
