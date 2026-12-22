#pragma once
namespace hexen::gpu {
// A chart has 4 known backgrounds, paired test/reference strips, and 12 rows.
// Shader samples are inputs to DWM. Never interpret them as observed scanout.
inline constexpr char shaders[] = R"lab(
cbuffer Settings : register(b0) {
    int2 sourceSize; int2 outputSize;
    int action; int hdrMode; float white; int reserved;
};
Texture2D<float4> image:register(t0);
#ifdef HEXEN_LIVE
cbuffer Alignment : register(b1) {
    float2 displacement; float editGain; float ageWeight;
    int2 origin; int lockMode; int regional;
};
cbuffer GridView : register(b2) {
    int2 grid1; int2 grid2;
    int splitX; int splitMode; int2 viewPad;
};
Texture2D<float4> currentProxy:register(t3);
#else
static const int2 origin=int2(0,0);
static const int2 grid1=int2(320,192);
static const int2 grid2=int2(384,224);
#endif
float4 vs(uint i:SV_VertexID):SV_Position {
    return float4(i==2?3:-1,i==1?3:-1,0,1);
}
float3 percept(float3 v) {
    float3 x=max(v/white,0);
    float3 t=min(x,1-.0625/max(x-.5,.25));
    return min(12.92*t,1.138*sqrt(t)-.138*t);
}
// Diagnostic variant: round at the same FP16 boundaries as the NEON path.
// f32tof16 alone can truncate. Use explicit nearest-even for normal values
// and the uniform step in the half subnormal range.
float3 halfRN(float3 v) {
    uint3 bits=asuint(v);
    uint3 rounded=(bits+4095u+((bits>>13)&1u))&0xffffe000u;
    return abs(v)<0.00006103515625 ? round(v*16777216.0)/16777216.0 : asfloat(rounded);
}
float3 perceptRN(float3 v) {
    float3 x=clamp(halfRN(v*halfRN(1/white)),0,512);
    float3 ratio=halfRN(halfRN(x-.75)/max(.25,halfRN(x-.5)));
    float3 t=x>.75?halfRN(.75+.25*ratio):x;
    return min(halfRN(halfRN(12.92)*t),
        max(0,halfRN(halfRN(halfRN(1.138)*halfRN(sqrt(t)))-halfRN(.138)*t)));
}
float4 proxy(int2 p) {
    // Quarter-cell taps on each configured source grid.
    bool first=grid1.y>0 && p.y<grid1.y;
    int2 grid=first?grid1:grid2;
    if(first && p.x>=grid1.x) return 0;
    if(!first) {
        p.y-=grid1.y;
        if(p.x>=grid2.x || p.y>=grid2.y) return 0;
    }
    int2 bound=sourceSize*grid.yx;
    int2 fit=min(grid,(bound+sourceSize.yx/2)/sourceSize.yx);
    p=clamp(p-(grid-fit)/2,0,fit-1);
    int2 a=((p*4+1)*sourceSize)/(fit*4);
    int2 b=((p*4+3)*sourceSize)/(fit*4);
    a+=origin; b+=origin;
    float3 top=image.Load(int3(a,0)).rgb+image.Load(int3(b.x,a.y,0)).rgb;
    float3 bottom=image.Load(int3(a.x,b.y,0)).rgb+image.Load(int3(b,0)).rgb;
    if (reserved && hdrMode) return float4(perceptRN(halfRN(halfRN(halfRN(top)+halfRN(bottom))*.25)),1);
    float3 s=(top+bottom)*.25;
    return float4(hdrMode?percept(s):s,1);
}
#ifdef HEXEN_COMPUTE_PROXY
RWTexture2D<float4> compactOutput:register(u0);
[numthreads(8,8,1)]
void csProxy(uint3 id:SV_DispatchThreadID) {
    if(id.x>=uint(max(grid1.x,grid2.x)) || id.y>=uint(grid1.y+grid2.y)) return;
    compactOutput[id.xy]=proxy(int2(id.xy));
}
#endif
Texture2D<float4> edits:register(t1);
Texture2D<float4> guides:register(t2);
#ifdef HEXEN_LIVE
Texture2D<float4> residualFlow:register(t4);
// The CPU fits the last completed proxy. Refine against this capture before
// lighting it, without waiting for its readback. One vector per 16x16 tile.
float4 refineMotion(int2 tile) {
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
}
#endif
float3 invCurve(float3 p) { return p*p*(.758+.242*p); }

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
        float range=1/(1+dot(diff,diff));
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
    // Same bright/neutral text roll-off as OverlayPostView's HDR/SDR paths.
    if(regional & 2) {
        if(hdrMode) {
            float mn=max(0,min(min(base.x,base.y),base.z)/white);
            float neutral=saturate((.25-max(0,peak-mn))/.20);
            float protect=max(neutral*saturate((peak-.60)/.35),saturate((peak-.85)/.15));
            relit=lerp(relit,base,.88*protect);
        } else if(peak>205./255.) {
            float mn=min(min(base.x,base.y),base.z);
            float wb=saturate((peak-205./255.)*(255./42.));
            float wn=saturate((48./255.-(peak-mn))*(255./36.));
            float wp=saturate((peak-238./255.)*(255./17.));
            relit=lerp(relit,base,.88*max(wb*wn,wp));
        }
    }
#endif
    return action==7 ? float4(relit,1) : float4(relit-base,0);
}
#ifdef HEXEN_REPLAY_WARP
// One translation from an immutable, finished FP16 image. Both the
// destination and the entire bilinear footprint need valid tiles.
bool canMove(int2 p) {
    int2 cell=(p*2+1)*grid2/(2*sourceSize);
    return guides.Load(int3(cell,0)).a>.5;
}
float4 bridgeView(int2 p) {
    float2 q=p-displacement;
    int2 a=int2(floor(q));
    float4 frozen=image.Load(int3(p+origin,0));
    if(any(a<0) || any(a+1>=sourceSize) || !canMove(p)) return frozen;
    if(!canMove(a) || !canMove(a+int2(1,0)) ||
       !canMove(a+int2(0,1)) || !canMove(a+1)) return frozen;
    float2 b=frac(q);
    a+=origin;
    return lerp(lerp(image.Load(int3(a,0)),image.Load(int3(a+int2(1,0),0)),b.x),
                lerp(image.Load(int3(a+int2(0,1),0)),image.Load(int3(a+1,0)),b.x),b.y);
}
// Isolated B -> C pass. The base is the original HDR texture, never a
// reprojected image. Synthetic constants occupy the replay's pose registers.
float4 lateView(int2 p) {
    float2 center=(sourceSize-1)*.5;
    float2 v=p-center;
    float sy,cy,sp,cp;
    sincos(displacement.x,sy,cy); sincos(displacement.y,sp,cp);
    float f=editGain;
    float z=cy*f-sy*v.x;
    float depth=sp*v.y+cp*z;
    float2 q=center+float2(cy*v.x+sy*f,cp*v.y-sp*z)*(f/max(.4*f,depth));
    if(depth<=.4*f || any(q<0) || any(q>=sourceSize-1))
        return image.Load(int3(p,0));
    int2 a=int2(q);
    float2 b=frac(q);
    return lerp(lerp(image.Load(int3(a,0)),image.Load(int3(a+int2(1,0),0)),b.x),
                lerp(image.Load(int3(a+int2(0,1),0)),image.Load(int3(a+1,0)),b.x),b.y);
}
#endif
float4 ps(float4 pos:SV_Position):SV_Target {
    int2 p=int2(pos.xy);
#ifdef HEXEN_REPLAY_WARP
    if(action==9) return lateView(p);
    if(action==10) return bridgeView(p);
#endif
#ifdef HEXEN_LIVE
    if(p.y>=outputSize.y) return 0;
    if(action==1) return proxy(p);
    if(action==2) return refineMotion(p);
    if(action==0) return float4(image.Load(int3(p+origin,0)).rgb,1);
    return reconstruct(p);
#else
    if(action>=7) return reconstruct(p);
    if(action==0) return image.Load(int3(p,0));
    if(action==1) return proxy(p);
    if(action==2 || p.y>=outputSize.y) return 0;
    int col=4*p.x/outputSize.x;
    int row=48*p.y/outputSize.y;
    bool ref=(8*p.x/outputSize.x)%2==1;
    float I=col==0?.5:col==1?.0625:col==2?.875:hdrMode?1.5:1;
    if(row>=12) return 0;
    float eps=row==0?0:row==1?1./4096:row==2?1./2048:row==3?1./1024:row==4?1./1023:1./255;
    float3 P=float3(.125,-.125,.03125);
    float a=eps;
    if(row==6) { P=.125; a=0; }
    if(row==7) { P=-.125; a=0; }
    if(row==8) { P=0; a=.25; }
    if(row==9) { P=.25; a=.25; }
    if(row==10) { P=.5; a=1; }
    if(row==11) { P=0; a=0; }
    if(row<6 && action==4) P+=a*I;
    if(row<6 && action==5) P+=a*.5;
    if(action==6 && row<8) {
        float3 D=saturate(I+P)-I;
        float3 q=max(D/max(1-I,1e-7),-D/max(I,1e-7));
        a=max(q.r,max(q.g,q.b));
        P=D+a*I;
    }
    return ref?float4(P+(1-a)*I,1):float4(P,a);
#endif
}
#ifdef HEXEN_LIVE
// Timed DX12 trial. Keep proxy, motion and unedited frames on their existing PSOs.
float4 psFinal(float4 pos:SV_Position):SV_Target { return reconstruct(int2(pos.xy)); }
#endif
#if defined(HEXEN_COMPUTE_PROXY) && defined(HEXEN_LIVE)
[numthreads(8,8,1)]
void csResolve(uint3 id:SV_DispatchThreadID) {
    if (any(id.xy>=uint2(outputSize))) return;
    int2 p=int2(id.xy);
    float4 value;
    if(action==2) value=refineMotion(p);
    else if(action==0) value=float4(image.Load(int3(p+origin,0)).rgb,1);
    else value=reconstruct(p);
    compactOutput[id.xy]=value;
}
#endif
)lab";

}
