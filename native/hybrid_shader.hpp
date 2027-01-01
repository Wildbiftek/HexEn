#pragma once
namespace hexen::gpu {
// A chart has 4 known backgrounds, paired test/reference strips, and 12 rows.
// Shader samples are inputs to DWM. Never interpret them as observed scanout.
inline constexpr char shaders[] = R"lab(
#ifdef HEXEN_ASYNC_VK
[[vk::push_constant]] cbuffer Frame {
    int2 sourceSize; int2 outputSize;
    int action; int hdrMode; float white; int reserved;
    float2 displacement; float editGain; float ageWeight;
    int2 origin; int lockMode; int regional;
    int2 grid1; int2 grid2;
    int splitX; int splitMode; int2 viewPad;
};
#ifdef HEXEN_VK_SHARED
[[vk::binding(0)]] Texture2D<float4> sharedFrame;
#else
[[vk::binding(0)]] ByteAddressBuffer frameBytes;
#endif
#ifdef HEXEN_VK_TILED
[[vk::binding(1)]] Texture2D<float4> tiledGuide;
[[vk::binding(2)]] Texture2D<float4> tiledEdit;
#elif defined(HEXEN_VK_TYPED)
[[vk::binding(1)]] Buffer<float4> guideTexels;
[[vk::binding(2)]] Buffer<float4> editTexels;
#else
[[vk::binding(1)]] ByteAddressBuffer guideBytes;
[[vk::binding(2)]] ByteAddressBuffer editBytes;
#endif
#ifdef HEXEN_VK_CAPTURE
[[vk::binding(3)]] Texture2D<float4> captureGrid;
#ifdef HEXEN_VK_FRAGMENT
[[vk::binding(4)]] ByteAddressBuffer flowBytes;
#else
[[vk::binding(4)]] RWByteAddressBuffer flowBytes;
#endif
#elif defined(HEXEN_VK_FRAGMENT)
[[vk::binding(3)]] ByteAddressBuffer proxyBytes;
[[vk::binding(4)]] ByteAddressBuffer flowBytes;
#else
[[vk::binding(3)]] RWByteAddressBuffer proxyBytes;
[[vk::binding(4)]] RWByteAddressBuffer flowBytes;
[[vk::binding(5)]] RWTexture2D<float4> frameOut;
#endif
float4 unpackPixel(uint2 v) { return f16tof32(uint4(v.x,v.x>>16,v.y,v.y>>16)&65535u); }
uint2 packPixel(float4 v) { uint4 t=f32tof16(v); return t.xz|(t.yw<<16); }
#ifdef HEXEN_VK_SHARED
float4 sourceAt(int2 xy) { return sharedFrame.Load(int3(xy,0)); }
#else
float4 sourceAt(int2 xy) { return unpackPixel(frameBytes.Load2(8*(xy.x+xy.y*sourceSize.x))); }
#endif
int proxyIndex(int2 xy) { return 8*(xy.x+xy.y*max(grid1.x,grid2.x)); }
float3 currentAt(int2 xy) {
    xy.y+=(reserved&2)?0:grid1.y;
#ifdef HEXEN_VK_CAPTURE
    return captureGrid.Load(int3(xy,0)).rgb;
#else
    return unpackPixel(proxyBytes.Load2(proxyIndex(xy))).rgb;
#endif
}
float4 guideAt(int2 xy) {
    if(any(xy<0) || any(xy>=grid2)) return 0;
#ifdef HEXEN_VK_TILED
    return tiledGuide.Load(int3(xy,0));
#elif defined(HEXEN_VK_TYPED)
    return guideTexels[xy.x+xy.y*grid2.x];
#else
    return unpackPixel(guideBytes.Load2(8*(xy.x+xy.y*grid2.x)));
#endif
}
int flowIndex(int2 xy) {return 8*(xy.x+xy.y*((grid2.x+15)/16));}
#else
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
cbuffer FoveaCB : register(b4) {
    float4 fov1x0; float4 fov1x1;
    float4 fov1y0; float4 fov1y1;
    float4 fov2x0; float4 fov2x1;
    float4 fov2y0; float4 fov2y1;
};
float fovAxis(float4 a0, float4 a1, float x, bool inv) {
    if (inv) x -= a0.z;
    float edge = clamp(x, a0.x, a0.y);
    float d = x - edge;
    float k = (d < 0.0) ? a1.x : a1.y;
    return edge + d / (1.0 + (inv ? -k : k) * abs(d)) + (inv ? 0.0 : a0.z);
}
Texture2D<float4> currentProxy:register(t3);
#else
static const int2 origin=int2(0,0);
static const int2 grid1=int2(320,192);
static const int2 grid2=int2(384,224);
#endif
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
#if defined(HEXEN_COMPUTE_PROXY) && !defined(HEXEN_ASYNC_VK) && defined(HEXEN_LIVE)
SamplerState areaSampler:register(s0);
// Exact continuous 2D box integral over source pixel rectangle [lo.x, hi.x) x [lo.y, hi.y)
// accumulated into (acc, wTot) using hardware bilinear paired-texel taps on full-res `image`.
void accumBoxExactDx12(float2 lo, float2 hi, float2 invTex, inout float3 acc, inout float wTot) {
    if (hi.x <= lo.x + 1e-5 || hi.y <= lo.y + 1e-5) return;
    int x0 = clamp(int(floor(lo.x)), 0, sourceSize.x - 1);
    int x1 = clamp(int(floor(hi.x - 1e-5)), x0, sourceSize.x - 1);
    int y0 = clamp(int(floor(lo.y)), 0, sourceSize.y - 1);
    int y1 = clamp(int(floor(hi.y - 1e-5)), y0, sourceSize.y - 1);
    [loop] for (int y = y0; y <= y1; y += 2) {
        float wy0 = max(0.0, min(hi.y, float(y + 1)) - max(lo.y, float(y)));
        float wy1 = (y + 1 <= y1) ? max(0.0, min(hi.y, float(y + 2)) - max(lo.y, float(y + 1))) : 0.0;
        float wys = wy0 + wy1;
        if (wys <= 0.0) continue;
        float vy = (float(origin.y) + float(y) + 0.5 + (wy1 / wys)) * invTex.y;
        float3 rowAcc = float3(0.0, 0.0, 0.0);
        float rowW = 0.0;
        [loop] for (int x = x0; x <= x1; x += 2) {
            float wx0 = max(0.0, min(hi.x, float(x + 1)) - max(lo.x, float(x)));
            float wx1 = (x + 1 <= x1) ? max(0.0, min(hi.x, float(x + 2)) - max(lo.x, float(x + 1))) : 0.0;
            float wxs = wx0 + wx1;
            if (wxs <= 0.0) continue;
            float ux = (float(origin.x) + float(x) + 0.5 + (wx1 / wxs)) * invTex.x;
            rowAcc += image.SampleLevel(areaSampler, float2(ux, vy), 0).rgb * wxs;
            rowW += wxs;
        }
        acc += rowAcc * wys;
        wTot += rowW * wys;
    }
}
float3 sampleBoxExactDx12(float2 a, float2 b) {
    uint tw, th;
    image.GetDimensions(tw, th);
    float2 invTex = 1.0 / float2(max(tw, 1u), max(th, 1u));
    float2 lo = clamp(a, float2(0.0, 0.0), float2(sourceSize));
    float2 hi = clamp(b, lo + 1e-4, float2(sourceSize));
    float3 acc = float3(0.0, 0.0, 0.0);
    float wTot = 0.0;
    accumBoxExactDx12(lo, hi, invTex, acc, wTot);
    return acc / max(wTot, 1e-6);
}
#endif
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
    int2 a, b;
#if !defined(HEXEN_ASYNC_VK) && defined(HEXEN_LIVE)
    float4 ax0=first?fov1x0:fov2x0, ax1=first?fov1x1:fov2x1;
    float4 ay0=first?fov1y0:fov2y0, ay1=first?fov1y1:fov2y1;
    if(ax1.z>0.0 && ay1.z>0.0) {
        int2 c=clamp(p-int2(ax1.w,ay1.w),int2(0,0),int2(ax1.z,ay1.z)-1);
#ifdef HEXEN_COMPUTE_PROXY
        if((viewPad.x&2)!=0) {
            float2 aF=float2(fovAxis(ax0,ax1,float(c.x),true)*sourceSize.x/ax0.w,
                             fovAxis(ay0,ay1,float(c.y),true)*sourceSize.y/ay0.w);
            float2 bF=float2(fovAxis(ax0,ax1,float(c.x+1),true)*sourceSize.x/ax0.w,
                             fovAxis(ay0,ay1,float(c.y+1),true)*sourceSize.y/ay0.w);
            float3 fs=sampleBoxExactDx12(aF,bF);
            return float4(hdrMode?percept(fs):(reserved?halfRN(fs):fs),1);
        }
#endif
        a=clamp(int2(floor(float2(fovAxis(ax0,ax1,c.x+.25,true)*sourceSize.x/ax0.w,
                                  fovAxis(ay0,ay1,c.y+.25,true)*sourceSize.y/ay0.w))),int2(0,0),sourceSize-1);
        b=clamp(int2(floor(float2(fovAxis(ax0,ax1,c.x+.75,true)*sourceSize.x/ax0.w,
                                  fovAxis(ay0,ay1,c.y+.75,true)*sourceSize.y/ay0.w))),int2(0,0),sourceSize-1);
    } else
#endif
    {
        p=clamp(p-(grid-fit)/2,0,fit-1);
        a=((p*4+1)*sourceSize)/(fit*4);
        b=((p*4+3)*sourceSize)/(fit*4);
    }
    a+=origin; b+=origin;
#ifdef HEXEN_ASYNC_VK
    float3 top=sourceAt(a).rgb+sourceAt(int2(b.x,a.y)).rgb;
    float3 bottom=sourceAt(int2(a.x,b.y)).rgb+sourceAt(b).rgb;
#else
    float3 top=image.Load(int3(a,0)).rgb+image.Load(int3(b.x,a.y,0)).rgb;
    float3 bottom=image.Load(int3(a.x,b.y,0)).rgb+image.Load(int3(b,0)).rgb;
#endif
    if (reserved && hdrMode) return float4(perceptRN(halfRN(halfRN(halfRN(top)+halfRN(bottom))*.25)),1);
    float3 s=(top+bottom)*.25;
    return float4(hdrMode?percept(s):(reserved?halfRN(s):s),1);
}
#ifdef HEXEN_COMPUTE_PROXY
RWTexture2D<float4> compactOutput:register(u0);
#ifdef HEXEN_UMA_PROXY
RWStructuredBuffer<uint2> cpuGrid:register(u1);
#endif
#ifdef HEXEN_AREA_PROXY
Texture2D<float4> areaMidTex:register(t5);
RWTexture2D<float4> areaMidOut:register(u2);
// Exact continuous 2D box integral accelerated by the 4x4 pre-averaged areaMidTex pyramid:
// Any full 4x4 interior blocks [mx0, mx1) x [my0, my1) are integrated via paired-bilinear taps
// on L2-hot areaMidTex (16x fewer pixels per tap!), while the <=3 px border strips use exact
// paired-bilinear taps on `image`. Mathematically identical to sampleBoxExactDx12!
float3 sampleMidBoxDx12(float2 aF, float2 bF) {
    uint tw, th;
    image.GetDimensions(tw, th);
    float2 invTex = 1.0 / float2(max(tw, 1u), max(th, 1u));
    float2 lo = clamp(aF, float2(0.0, 0.0), float2(sourceSize));
    float2 hi = clamp(bF, lo + 1e-4, float2(sourceSize));

    int mx0 = int(ceil(lo.x * 0.25));
    int mx1 = min(int(floor(hi.x * 0.25)), sourceSize.x / 4);
    int my0 = int(ceil(lo.y * 0.25));
    int my1 = min(int(floor(hi.y * 0.25)), sourceSize.y / 4);
    int2 midSize = (sourceSize + 3) / 4;

    float3 acc = float3(0.0, 0.0, 0.0);
    float wTot = 0.0;
    bool useMid = (mx1 > mx0 && my1 > my0);
    float2 inLo = float2(float(mx0 * 4), float(my0 * 4));
    float2 inHi = float2(float(mx1 * 4), float(my1 * 4));
    if (useMid) {
        float2 invMid = 1.0 / float2(max(midSize.x, 1), max(midSize.y, 1));
        [loop] for (int my = my0; my < my1; my += 2) {
            float cy = (my + 1 < my1) ? 2.0 : 1.0;
            float vy = (float(my) + 0.5 * cy) * invMid.y;
            float3 rowAcc = float3(0.0, 0.0, 0.0);
            float rowW = 0.0;
            [loop] for (int mx = mx0; mx < mx1; mx += 2) {
                float cx = (mx + 1 < mx1) ? 2.0 : 1.0;
                float ux = (float(mx) + 0.5 * cx) * invMid.x;
                rowAcc += areaMidTex.SampleLevel(areaSampler, float2(ux, vy), 0).rgb * cx;
                rowW += cx;
            }
            acc += rowAcc * (cy * 16.0);
            wTot += rowW * (cy * 16.0);
        }
    }
    // Single loop over border strips (or full box when !useMid) avoids 5x inlining of
    // accumBoxExactDx12, keeping Adreno register pressure low & wave occupancy high.
    int nRects = useMid ? 4 : 1;
    [loop] for (int r = 0; r < nRects; ++r) {
        float2 rLo = lo;
        float2 rHi = hi;
        if (useMid) {
            if (r == 0)      { rLo = lo;                     rHi = float2(hi.x, inLo.y); }
            else if (r == 1) { rLo = float2(lo.x, inHi.y);   rHi = hi; }
            else if (r == 2) { rLo = float2(lo.x, inLo.y);   rHi = float2(inLo.x, inHi.y); }
            else             { rLo = float2(inHi.x, inLo.y); rHi = float2(hi.x, inHi.y); }
        }
        accumBoxExactDx12(rLo, rHi, invTex, acc, wTot);
    }
    return acc / max(wTot, 1e-6);
}
[numthreads(8,8,1)]
void csAreaMid(uint3 id:SV_DispatchThreadID) {
    int2 midSize=(sourceSize+3)/4;
    int2 m=int2(id.xy);
    if(m.x>=midSize.x || m.y>=midSize.y) return;
    int2 s0=m*4;
    if(s0.x+4<=sourceSize.x && s0.y+4<=sourceSize.y) {
        uint tw,th;
        image.GetDimensions(tw,th);
        float2 invTex=1.0/float2(tw,th);
        float2 base=float2(origin+s0);
        float3 s=(image.SampleLevel(areaSampler,(base+float2(1,1))*invTex,0).rgb+
                  image.SampleLevel(areaSampler,(base+float2(3,1))*invTex,0).rgb+
                  image.SampleLevel(areaSampler,(base+float2(1,3))*invTex,0).rgb+
                  image.SampleLevel(areaSampler,(base+float2(3,3))*invTex,0).rgb)*.25;
        areaMidOut[m]=float4(s,1);
    } else {
        int2 s1=min(sourceSize,s0+4);
        float3 acc=0;
        float cnt=0;
        [loop] for(int y=s0.y;y<s1.y;++y) {
            [loop] for(int x=s0.x;x<s1.x;++x) {
                acc+=image.Load(int3(int2(x,y)+origin,0)).rgb;
                cnt+=1;
            }
        }
        areaMidOut[m]=float4(acc/max(cnt,1.),1);
    }
}
float4 areaProxy(int2 p) {
    bool first=grid1.y>0 && p.y<grid1.y;
    int2 grid=first?grid1:grid2;
    if(first && p.x>=grid1.x) return 0;
    if(!first) {
        p.y-=grid1.y;
        if(p.x>=grid2.x || p.y>=grid2.y) return 0;
    }
#if !defined(HEXEN_ASYNC_VK) && defined(HEXEN_LIVE)
    float4 fax0=first?fov1x0:fov2x0, fax1=first?fov1x1:fov2x1;
    float4 fay0=first?fov1y0:fov2y0, fay1=first?fov1y1:fov2y1;
    if(fax1.z>0.0 && fay1.z>0.0) {
        int2 c=clamp(p-int2(fax1.w,fay1.w),int2(0,0),int2(fax1.z,fay1.z)-1);
        if((viewPad.x&2)!=0) {
            float2 aF=float2(fovAxis(fax0,fax1,float(c.x),true)*sourceSize.x/fax0.w,
                             fovAxis(fay0,fay1,float(c.y),true)*sourceSize.y/fay0.w);
            float2 bF=float2(fovAxis(fax0,fax1,float(c.x+1),true)*sourceSize.x/fax0.w,
                             fovAxis(fay0,fay1,float(c.y+1),true)*sourceSize.y/fay0.w);
            float3 fs=sampleMidBoxDx12(aF,bF);
            return float4(hdrMode?percept(fs):fs,1);
        }
        int2 a=clamp(int2(floor(float2(fovAxis(fax0,fax1,c.x+.25,true)*sourceSize.x/fax0.w,
                                       fovAxis(fay0,fay1,c.y+.25,true)*sourceSize.y/fay0.w))),int2(0,0),sourceSize-1)+origin;
        int2 b=clamp(int2(floor(float2(fovAxis(fax0,fax1,c.x+.75,true)*sourceSize.x/fax0.w,
                                       fovAxis(fay0,fay1,c.y+.75,true)*sourceSize.y/fay0.w))),int2(0,0),sourceSize-1)+origin;
        float3 top=image.Load(int3(a,0)).rgb+image.Load(int3(b.x,a.y,0)).rgb;
        float3 bottom=image.Load(int3(a.x,b.y,0)).rgb+image.Load(int3(b,0)).rgb;
        float3 fs=(top+bottom)*.25;
        return float4(hdrMode?percept(fs):fs,1);
    }
#endif
    int2 bound=sourceSize*grid.yx;
    int2 fit=min(grid,(bound+sourceSize.yx/2)/sourceSize.yx);
    p=clamp(p-(grid-fit)/2,0,fit-1);
    int2 midSize=(sourceSize+3)/4;
    float2 scale=float2(sourceSize)/float2(fit);
    float2 aF=float2(p)*scale;
    float2 bF=float2(p+1)*scale;
    int2 loM=max(int2(0,0),int2(floor(aF*.25)));
    int2 hiM=max(loM,min(midSize-1,int2(floor((bF-1e-5)*.25))));
    float3 acc=0;
    float wSum=0;
    [loop] for(int my=loM.y;my<=hiM.y;++my) {
        float wy=min(bF.y,float(min(sourceSize.y,my*4+4)))-max(aF.y,float(my*4));
        if(wy<=0) continue;
        float3 rowAcc=0;
        float rowW=0;
        [loop] for(int mx=loM.x;mx<=hiM.x;++mx) {
            float wx=min(bF.x,float(min(sourceSize.x,mx*4+4)))-max(aF.x,float(mx*4));
            if(wx<=0) continue;
            rowAcc+=areaMidTex.Load(int3(mx,my,0)).rgb*wx;
            rowW+=wx;
        }
        acc+=rowAcc*wy;
        wSum+=rowW*wy;
    }
    float3 s=acc/max(wSum,1e-6);
    return float4(hdrMode?percept(s):s,1);
}
#endif
[numthreads(8,8,1)]
void csProxy(uint3 id:SV_DispatchThreadID) {
    if(id.x>=uint(max(grid1.x,grid2.x)) || id.y>=uint(grid1.y+grid2.y)) return;
#ifdef HEXEN_AREA_PROXY
    float4 v=areaProxy(int2(id.xy));
#ifdef HEXEN_SLIP
    // Reuse otherwise ignored alpha on the compact readback. RGB remains
    // exactly the area proxy consumed by Hexagon and local refinement.
#ifdef HEXEN_SLIP_CAMERA
    if(viewPad.y==0 && id.x<160 && id.y>=96 && id.y<288) {
        int2 tile=int2(id.x,id.y%96)/32;
        int2 midSize=(sourceSize+3)/4;
        int2 center=clamp((2*tile+1)*midSize/int2(10,6),32,midSize-32);
        float2 uv=(center+2*(int2(id.xy)&31)-31)/float2(midSize);
        float3 rgb;
        if(id.y<192) rgb=areaMidTex.Load(int3(center+(int2(id.xy)&31)-16,0)).rgb;
        else rgb=areaMidTex.SampleLevel(areaSampler,uv,0).rgb;
        float lum=dot(rgb,float3(.25,.5,.25));
        v.a=round(255*(hdrMode?sqrt(saturate(lum/max(.001,white))):saturate(lum)));
    }
#endif
    if(viewPad.y==0 && id.x<160 && id.y<96) {
        int2 patchId=int2(id.xy)/32;
        int2 center=(2*patchId+1)*sourceSize/int2(10,6);
        int2 p=center+(int2(id.xy)&31)-16;
        float3 rgb=image.Load(int3(p+origin,0)).rgb;
        float lum=dot(rgb,float3(.25,.5,.25));
        v.a=round(255*(hdrMode?sqrt(saturate(lum/max(.001,white))):saturate(lum)));
    }
#endif
#else
    float4 v=proxy(int2(id.xy));
#endif
#ifdef HEXEN_UMA_PROXY
#ifdef HEXEN_ADAPT_INPUT
    if(viewPad.y==0) {
        compactOutput[id.xy]=v;
        return;
    }
    // No consumer visits padding beside the narrower first grid.
    if(id.y<uint(grid1.y) && id.x>=uint(grid1.x)) return;
#endif
    if(id.y>=uint(grid1.y) && id.x<uint(grid2.x))
#ifdef HEXEN_COMPACT_G2_ONLY
        compactOutput[uint2(id.x,id.y-uint(grid1.y))]=v;
#else
        compactOutput[id.xy]=v;
#endif
    uint4 bits=f32tof16(v);
    cpuGrid[id.y*uint(max(grid1.x,grid2.x))+id.x]=bits.xz|(bits.yw<<16);
#else
    compactOutput[id.xy]=v;
#endif
}
#endif
#ifndef HEXEN_ASYNC_VK
#ifdef HEXEN_SYNC_LINEAR
Buffer<float4> edits:register(t1);
#else
Texture2D<float4> edits:register(t1);
#endif
Texture2D<float4> guides:register(t2);
#ifdef HEXEN_LIVE
Texture2D<float4> residualFlow:register(t4);
#endif
#endif
#ifdef HEXEN_LIVE
// The CPU fits the last completed proxy. Refine against this capture before
// lighting it, without waiting for its readback. One vector per 8x8 (regional&256) or 16x16 tile.
#ifdef HEXEN_WIDE_REFINE
float4 refineMotion(int2 tile) {
    const bool flow8x8 = ((regional & 256) != 0);
    const int kTile = flow8x8 ? 8 : 16;
    const int kHalfTile = flow8x8 ? 4 : 8;
    const int kStep = flow8x8 ? 3 : 6;
    int2 center=min(tile*kTile+kHalfTile,grid2-(kStep+1));
    int2 prior=int2(round(displacement));
    float3 now[9];
    [unroll] for(int j=0;j<9;j++) {
        int2 p=clamp(center+int2(j%3-1,j/3-1)*kStep,0,grid2-1);
#ifdef HEXEN_ASYNC_VK
        now[j]=currentAt(p);
#else
        now[j]=currentProxy.Load(int3(p+int2(0,(viewPad.x&1)?0:grid1.y),0)).rgb;
#endif
    }
    float best=1e5, runner=1e5, initial=0;
    int2 chosen=0;
    [loop] for(int i=-1;i<289;i++) {
        int2 d=i<0 ? int2(0,0) : int2(i%17-8,i/17-8);
        if(i==144) continue;
        float cost=0;
        [unroll] for(int j=0;j<9;j++) {
            int2 p=clamp(center+int2(j%3-1,j/3-1)*kStep,0,grid2-1);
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
    // Ambiguity, occlusions and cuts never authorize a new displacement.
    if(best>=.77*initial || best>.82 || runner-best<.020) return 0;
    return float4(float2(prior+chosen)-displacement,0,0);
}
#else
float4 refineMotion(int2 tile) {
    const bool flow8x8 = ((regional & 256) != 0);
    const int kTile = flow8x8 ? 8 : 16;
    const int kHalfTile = flow8x8 ? 4 : 8;
    const int kStep = flow8x8 ? 3 : 6;
    int2 center=min(tile*kTile+kHalfTile,grid2-(kStep+1));
    int2 prior=int2(round(displacement));
    float best=1e5, runner=1e5, initial=0;
    int2 chosen=0;
    [loop] for(int i=-1;i<81;i++) {
        int2 d=i<0 ? int2(0,0) : int2(i%9-4,i/9-4);
        if(i==40) continue;
        float cost=0;
        [unroll] for(int j=0;j<9;j++) {
            int2 p=clamp(center+int2(j%3-1,j/3-1)*kStep,0,grid2-1);
#ifdef HEXEN_ASYNC_VK
            float3 now=currentAt(p);
            float4 ref=guideAt(p-prior-d);
#else
            float3 now=currentProxy.Load(int3(p+int2(0,(viewPad.x&1)?0:grid1.y),0)).rgb;
            float4 ref=guides.Load(int3(p-prior-d,0));
#endif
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
#endif
float3 invCurve(float3 p) { return p*p*(.758+.242*p); }

// Identical configured grid for the outputs. 'prepared' applies the
// constant gain once on Oryon. In the raw variant the shader owns gain.
#ifdef HEXEN_LAB_BUFFER
ByteAddressBuffer linearBase:register(t5);
ByteAddressBuffer linearGuide:register(t6);
ByteAddressBuffer linearEdit:register(t7);
float3 unpackRGB(uint2 raw) {
    return f16tof32(uint3(raw.x,raw.x>>16,raw.y)&65535u);
}
#endif
#ifdef HEXEN_SLIP_CAMERA
cbuffer CameraField:register(b3) { uint4 shifts[4]; };
int tileIndex(int2 p) {
    // The numerator is integral. A quarter-unit bias protects exact
    // boundaries against reciprocal rounding without crossing the next one
    // (even the largest D3D12 texture only reaches 81915 in the numerator).
    int2 cell=int2((p*float2(5,3)+.25)/float2(sourceSize));
    return cell.x+5*cell.y;
}
float2 shiftAt(int idx) {
    int word=int(shifts[idx/4][idx%4]);
    return float2((word<<16)>>16,word>>16)/64.;
}
#ifdef HEXEN_HOLD_MASK_CS
RWTexture2D<unorm float> holdOut:register(u0);
SamplerState holdSampler:register(s0);
groupshared float2 holdTile[12][12];
groupshared uint holdCore[10][10];
[numthreads(8,8,1)]
void csHoldMask(uint3 gid:SV_GroupID,uint3 tid:SV_GroupThreadID,uint gi:SV_GroupIndex) {
    int2 fit=min(grid2,(sourceSize*grid2.yx+sourceSize.yx/2)/sourceSize.yx);
    int2 off=(grid2-fit)/2;
    int yOff=(viewPad.x&1)?0:grid1.y;
    uint tw=1,th=1;
    edits.GetDimensions(tw,th);
    float2 invDim=1.0/float2(tw,th);
    float2 scale=float2(sourceSize)/float2(fit);
    float2 invScale=float2(fit)/float2(sourceSize);
    int2 groupBase=int2(gid.xy)*8-2;
    [loop] for(int idx=int(gi);idx<144;idx+=64) {
        int ax=idx%12,ay=idx/12;
        int2 c=clamp(groupBase+int2(ax,ay),0,grid2-1);
        float2 pC=clamp((float2(c-off)+.5)*scale,0,float2(sourceSize-1));
        int tIdx=tileIndex(int2(pC));
        bool moving=(viewPad.y&65536)!=0 || (viewPad.y&(1<<tIdx))!=0;
        float2 vHalf=moving ? shiftAt((viewPad.y&65536)?0:tIdx) : float2(0,0);
        float2 vCell=(2.0*vHalf)*invScale;
        float3 cur=image.Load(int3(c+int2(0,yOff),0)).rgb;
        float3 pStill=edits.Load(int3(c+int2(0,yOff),0)).rgb;
        float2 mv=clamp(float2(c)-vCell,0,float2(grid2-1));
        float3 pMoved=edits.SampleLevel(holdSampler,(mv+float2(.5,.5+float(yOff)))*invDim,0).rgb;
        holdTile[ay][ax]=float2(dot(abs(cur-pStill),float3(1,1,1)),
                                moving?dot(abs(cur-pMoved),float3(1,1,1)):0);
    }
    GroupMemoryBarrierWithGroupSync();
    [loop] for(int bidx=int(gi);bidx<100;bidx+=64) {
        int bx=bidx%10,by=bidx/10;
        float eStill=0,eMoved=0;
        [unroll] for(int dy=-1;dy<=1;++dy) [unroll] for(int dx=-1;dx<=1;++dx) {
            float2 v=holdTile[by+1+dy][bx+1+dx];
            eStill+=v.x;
            eMoved+=v.y;
        }
        float2 ctr=holdTile[by+1][bx+1];
        bool core=(ctr.x<.020) && ((eStill+.020<eMoved) || (ctr.x<.012 && ctr.x+.018<ctr.y));
        holdCore[by][bx]=core?1u:0u;
    }
    GroupMemoryBarrierWithGroupSync();
    int2 cell=int2(gid.xy)*8+int2(tid.xy);
    if(any(cell>=grid2)) return;
    int lx=int(tid.x),ly=int(tid.y);
    bool hold=holdCore[ly+1][lx+1]!=0u;
    if(!hold) {
        uint nb=holdCore[ly][lx+1]|holdCore[ly+2][lx+1]|holdCore[ly+1][lx]|holdCore[ly+1][lx+2]|
                holdCore[ly][lx]|holdCore[ly][lx+2]|holdCore[ly+2][lx]|holdCore[ly+2][lx+2];
        if(nb!=0u) hold=true;
    }
    holdOut[cell]=hold?1.0:0.0;
}
#endif
#endif
#ifndef HEXEN_HOLD_MASK_CS
#ifdef HEXEN_SLIP_CAMERA
Texture2D<float> holdMask:register(t5);
bool cellHeld(float2 px) {
    int2 fit=min(grid2,(sourceSize*grid2.yx+sourceSize.yx/2)/sourceSize.yx);
    float2 c=(grid2-fit)*.5+(px+.5)*(float2(fit)/float2(sourceSize))-.5;
    int2 ic=clamp(int2(round(c)),0,grid2-1);
    return holdMask.Load(int3(ic,0))>.5;
}
#ifdef HEXEN_GROUND_CUBIC
float3 catmull(float3 a,float3 b,float3 c,float3 d,float t) {
    return b+.5*t*(c-a+t*(2*a-5*b+4*c-d+t*(3*(b-c)+d-a)));
}
float3 cubicRow(int2 b,float t) {
    return catmull(image.Load(int3(b-int2(1,0),0)).rgb,image.Load(int3(b,0)).rgb,
                   image.Load(int3(b+int2(1,0),0)).rgb,image.Load(int3(b+int2(2,0),0)).rgb,t);
}
#endif
float2 projectCameraRaw(int2 p) {
    [branch] if(viewPad.y&65536) {
        float2 uniformPoint=p-shiftAt(0);
        return any(uniformPoint<0) || any(uniformPoint>sourceSize-1) ? float2(p) : uniformPoint;
    }
    int idx=tileIndex(p);
    if(!(viewPad.y&(1<<idx))) return p;
    float2 center=shiftAt(idx);
    [branch] if(viewPad.y&131072) {
        float2 pointOnLayer=p-center;
        if(any(pointOnLayer<0) || any(pointOnLayer>sourceSize-1)) return p;
        int2 low=int2(pointOnLayer),high=int2(ceil(pointOnLayer));
        [branch] if(tileIndex(low)==idx && tileIndex(high)==idx) return pointOnLayer;
        [unroll] for(int tap=0;tap<4;tap++) {
            int other=tileIndex(int2(tap&1?high.x:low.x,tap&2?high.y:low.y));
            if(!(viewPad.y&(1<<other)) || any(shiftAt(other)!=center)) return p;
        }
        return pointOnLayer;
    }
    float2 gridPos=clamp((p+.5)*float2(5,3)/sourceSize-.5,0,float2(4,2));
    int2 start=min(int2(gridPos),int2(3,1));
    float2 f=gridPos-start;
    float2 delta=0;
    // Interpolate neighboring shifts within the same motion layer only.
    [unroll] for(int i=0;i<4;i++) {
        int j=start.x+5*start.y+(i&1)+5*(i>>1);
        float2 d=shiftAt(j)-center;
        float w=(i&1?f.x:1-f.x)*(i&2?f.y:1-f.y);
        if((viewPad.y&(1<<j)) && dot(d,d)<=1+.12*dot(center,center)) delta+=w*d;
    }
    float2 q=p-(center+delta);
    if(any(q<0) || any(q>sourceSize-1)) return p;
    int2 a=int2(q), b=int2(ceil(q));
    int mask=(1<<tileIndex(a))|(1<<tileIndex(b))|(1<<tileIndex(int2(a.x,b.y)))|(1<<tileIndex(int2(b.x,a.y)));
    if((viewPad.y&mask)!=mask) return p;
    // At a depth boundary both tiles can be confident about different
    // velocities. Never pull a foreground sample into the background.
    [branch] if(mask!=(1<<idx)) {
        [unroll] for(int t=0;t<4;t++) {
            int2 tap=int2(t&1?b.x:a.x,t&2?b.y:a.y);
            float2 diff=shiftAt(tileIndex(tap))-center;
            if(dot(diff,diff)>1+.12*dot(center,center)) return p;
        }
    }
    return q;
}
float2 projectCamera(int2 p) {
    float2 q=projectCameraRaw(p);
    if((viewPad.y&524288) && any(q!=float2(p)) && (cellHeld(float2(p)) || cellHeld(q))) return p;
    return q;
}
#endif
float4 reconstruct(int2 p) {
#ifdef HEXEN_SLIP_CAMERA
    float2 projected=p;
    [branch] if(viewPad.y&32768) projected=projectCamera(p);
    float3 base;
    [branch] if(all(projected==floor(projected))) {
        base=image.Load(int3(int2(projected)+origin,0)).rgb;
    } else {
        // Explicit source taps keep the half-pixel phase exact across a
        // bright HDR edge, even for odd-sized capture surfaces and crops.
        int2 lo=int2(projected)+origin, hi=int2(ceil(projected))+origin;
        float2 f=frac(projected);
        float3 top=lerp(image.Load(int3(lo,0)).rgb,image.Load(int3(hi.x,lo.y,0)).rgb,f.x);
        float3 bottom=lerp(image.Load(int3(lo.x,hi.y,0)).rgb,image.Load(int3(hi,0)).rgb,f.x);
        base=lerp(top,bottom,f.y);
#ifdef HEXEN_GROUND_CUBIC
        // Keep the entire footprint inside the accepted motion layer. At
        // tile seams or crop borders retain the guarded bilinear projection.
        int2 a=lo-origin-1,d=lo-origin+2;
        [branch] if(all(a>=0) && all(d<sourceSize) &&
                    tileIndex(a)==tileIndex(p) && tileIndex(d)==tileIndex(p)) {
            float3 c=cubicRow(lo,f.x);
            [branch] if(f.y!=0)
                c=catmull(cubicRow(lo-int2(0,1),f.x),c,cubicRow(lo+int2(0,1),f.x),
                          cubicRow(lo+int2(0,2),f.x),f.y);
            float3 c00=image.Load(int3(lo,0)).rgb, c01=image.Load(int3(hi.x,lo.y,0)).rgb;
            float3 c10=image.Load(int3(lo.x,hi.y,0)).rgb, c11=image.Load(int3(hi,0)).rgb;
            base=clamp(c,min(min(c00,c01),min(c10,c11)),max(max(c00,c01),max(c10,c11)));
        }
#endif
    }
    if(action==0) return float4(base,1);
#elif defined(HEXEN_ASYNC_VK)
    float3 base=sourceAt(p+origin).rgb;
#elif defined(HEXEN_LAB_BUFFER)
    float3 base=unpackRGB(linearBase.Load2(8*(p.x+p.y*sourceSize.x)));
#else
    float3 base=image.Load(int3(p+origin,0)).rgb;
#endif
#if defined(HEXEN_LIVE)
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
#ifdef HEXEN_DRAW_FIT
    int2 fit=int2((viewPad.x>>1)&32767,viewPad.x>>16);
#elif defined(HEXEN_VK_TYPED)
    int2 fit=int2(viewPad.y&65535,viewPad.y>>16);
#else
    int2 fit=min(grid,(sourceSize*grid.yx+sourceSize.yx/2)/sourceSize.yx);
#endif
#ifdef HEXEN_SLIP_CAMERA
    float2 screenPt = projected;
#else
    float2 screenPt = float2(p);
#endif
    float2 coord;
#if !defined(HEXEN_ASYNC_VK) && defined(HEXEN_LIVE)
    if (fov2x1.z > 0.0 && fov2y1.z > 0.0) {
        coord = float2(fov2x1.w, fov2y1.w) +
                float2(fovAxis(fov2x0, fov2x1, (screenPt.x + .5) * fov2x0.w / sourceSize.x, false),
                       fovAxis(fov2y0, fov2y1, (screenPt.y + .5) * fov2y0.w / sourceSize.y, false)) - .5;
    } else
#endif
    {
        coord = (grid - fit) / 2 + (screenPt + .5) * (float2(fit) / sourceSize) - .5;
    }
#if defined(HEXEN_LIVE) && !defined(HEXEN_SYNC_DRAW)
    int2 cell=clamp(int2(floor(coord+.5)),0,grid-1);
    coord-=displacement;
#ifdef HEXEN_ASYNC_VK
    if(regional & 4) coord-=unpackPixel(flowBytes.Load2(flowIndex(cell/16))).xy;
#else
    if(regional & 4) coord-=residualFlow.Load(int3((regional & 256) ? (cell >> 3) : (cell >> 4),0)).xy;
#endif
    const bool contAsync = (regional & 8) != 0;
    float borderKeep = 1.0;
    if (!contAsync) {
        if(any(coord<-.5) || any(coord>grid-.5)) return float4(base,1);
    } else {
        float2 oob = max(0, max(-coord, coord - float2(grid - 1)));
        borderKeep = saturate(1.0 - max(oob.x, oob.y) * 0.25);
    }
#endif
    coord=clamp(coord,0,grid-1);
    int2 start=int2(coord);
    float2 fracXY=coord-start;
    float total=0,best=0;
    float3 sum=0;
#if defined(HEXEN_LIVE) && !defined(HEXEN_SYNC_DRAW)
#ifdef HEXEN_ASYNC_VK
    float3 now=currentAt(cell);
#else
    float3 now=currentProxy.Load(int3(cell+int2(0,(viewPad.x&1)?0:grid1.y),0)).rgb;
#endif
    float mismatch=3;
    float visible=0;
#endif
    [unroll] for (int k=0;k<4;k++) {
        int2 q=int2(k%2,k/2);
        int3 uv=int3(min(start+q,grid-1),0);
#ifdef HEXEN_ASYNC_VK
        float4 saved=guideAt(uv.xy);
#elif defined(HEXEN_LAB_BUFFER)
        int address=8*(uv.x+uv.y*grid.x);
        float4 saved=float4(unpackRGB(linearGuide.Load2(address)),1);
#else
#ifdef HEXEN_MATCHED_GUIDE
        // The Sync lease pins both proxy grids until this draw retires.
        float4 saved=currentProxy.Load(uv+int3(0,(viewPad.x&1)?0:grid1.y,0));
#else
        float4 saved=guides.Load(uv);
#endif
#endif
        float3 diff=(nativeP-saved.rgb)*7.416198487;
        float lden=1+0.9*max(0,max(max(max(nativeP.x,nativeP.y),nativeP.z),max(max(saved.x,saved.y),saved.z))-0.25);
        float lden2=lden*lden;
        float range=lden2/(lden2+dot(diff,diff));
        float2 spatial=lerp(1-fracXY,fracXY,float2(q));
#if defined(HEXEN_LIVE) && !defined(HEXEN_SYNC_DRAW)
        // Rejected taps must have no influence on range, hue or normalization.
        if((regional & 1) && saved.a<.5) continue;
        mismatch=min(mismatch,dot(abs(now-saved.rgb),float3(1,1,1)));
        visible+=saved.a*spatial.x*spatial.y;
#endif
        float wt=spatial.x*spatial.y*range;
#ifdef HEXEN_VK_TILED
        sum+=tiledEdit.Load(int3(uv.xy,0)).rgb*wt;
#elif defined(HEXEN_VK_TYPED)
        sum+=editTexels[uv.x+uv.y*grid.x].rgb*wt;
#elif defined(HEXEN_ASYNC_VK)
        sum+=unpackPixel(editBytes.Load2(8*(uv.x+uv.y*grid.x))).rgb*wt;
#elif defined(HEXEN_LAB_BUFFER)
        sum+=unpackRGB(linearEdit.Load2(address))*wt;
#else
#ifdef HEXEN_SYNC_LINEAR
        sum+=edits[uv.x+uv.y*grid.x].rgb*wt;
#else
        sum+=edits.Load(uv).rgb*wt;
#endif
#endif
        best=max(best,range);
        total+=wt;
    }
#ifdef HEXEN_SYNC_DRAW
    // Same capture, no alignment or age attenuation. Live HUD protection
    // still runs below. Keep identical weighting and normalization when !(regional & 8).
    if(total<=0) return float4(base,1);
    float conf=saturate(3.5*total);
    float3 delta=sum*editGain/(total+1e-6);
    if (regional & 8) {
        if (lockMode > 0) conf *= (lockMode >= 2 ? best * best : best);
        float kAmb = (lockMode >= 2) ? 0.45 : (lockMode == 1 ? 0.68 : 0.78);
        float cChr = (lockMode >= 2) ? (0.20 + 0.80 * conf) : (lockMode == 1 ? (0.30 + 0.70 * conf) : 1.0);
        float cEff = kAmb + (1.0 - kAmb) * conf;
        float lum = dot(delta, float3(.25, .5, .25));
        delta = lerp(lum.xxx, delta, cChr) * cEff;
    } else {
        delta *= conf;
    }
#elif defined(HEXEN_LIVE)
    float conf=0;
    float3 delta=0;
    if (!contAsync) {
        if(total<=0) return float4(base,1);
        conf=saturate(3.5*total)*(lockMode==2?best*best:lockMode?best:1);
        if(regional & 1) {
            // Validate on the actual image even when CPU alignment came from
            // the preceding proxy. At a fine edge allow either side to match.
            conf*=smoothstep(.5,1,visible)*(1-smoothstep(.28,.50,mismatch));
        }
        delta=sum*editGain*ageWeight/(total+1e-6);
        float lum=dot(delta,float3(.25,.5,.25));
        delta=lerp(lum.xxx,delta,lockMode?conf:1)*conf;
    } else {
        // Two-band continuous Async reconstruction: surface-locked detail + halo-free
        // broad ambient lighting floor across parallax, disocclusions, and pan borders.
        if (total > 0) {
            conf=saturate(3.5*total)*(lockMode==2?best*best:lockMode?best:1)*borderKeep;
            if (regional & 1) {
                conf*=smoothstep(.5,1,visible)*(1-smoothstep(.28,.50,mismatch));
            }
        }
        float detailW = (regional & 16) ? 0.0 : conf;
        float3 detailRaw = (total > 0) ? (sum / (total + 1e-6)) : 0;
        float detailLum = dot(detailRaw, float3(.25, .5, .25));
        float3 detailPart = lerp(detailLum.xxx, detailRaw, lockMode ? detailW : 1) * detailW;
        float3 ambPart = 0;
        [branch] if (detailW < 0.98) {
            int2 astep = max(int2(3, 3), grid / 32);
            int2 awide = max(int2(6, 5), grid / 20);
            float3 ambSum = 0;
            float3 jbSum = 0;
            float jbW = 0;
            [unroll] for (int ak = 0; ak < 8; ++ak) {
                int2 aoff = (ak < 4)
                    ? ((ak == 0) ? int2(-astep.x, 0) : (ak == 1) ? int2(astep.x, 0)
                                 : (ak == 2) ? int2(0, -astep.y) : int2(0, astep.y))
                    : int2((ak & 1) ? awide.x : -awide.x, (ak & 2) ? awide.y : -awide.y);
                int2 auv = clamp(start + aoff, 0, grid - 1);
#ifdef HEXEN_VK_TILED
                float3 ae = tiledEdit.Load(int3(auv, 0)).rgb;
                float4 ag = tiledGuide.Load(int3(auv, 0));
#elif defined(HEXEN_VK_TYPED)
                float3 ae = editTexels[auv.x + auv.y * grid.x].rgb;
                float4 ag = guideTexels[auv.x + auv.y * grid.x];
#elif defined(HEXEN_ASYNC_VK)
                float3 ae = unpackPixel(editBytes.Load2(8 * (auv.x + auv.y * grid.x))).rgb;
                float4 ag = guideAt(auv);
#elif defined(HEXEN_LAB_BUFFER)
                float3 ae = unpackRGB(linearEdit.Load2(8 * (auv.x + auv.y * grid.x)));
                float4 ag = float4(unpackRGB(linearGuide.Load2(8 * (auv.x + auv.y * grid.x))), 1);
#else
#ifdef HEXEN_SYNC_LINEAR
                float3 ae = edits[auv.x + auv.y * grid.x].rgb;
#else
                float3 ae = edits.Load(int3(auv, 0)).rgb;
#endif
                float4 ag = guides.Load(int3(auv, 0));
#endif
                ambSum += ae;
                if (!(regional & 16) && ag.a > 0.5) {
                    float cd = dot(abs(nativeP - ag.rgb), float3(1, 1, 1));
                    if (cd < 0.20) {
                        float wt = ((ak < 4) ? 1.4 : 0.9) / (1.0 + 130.0 * cd * cd);
                        jbSum += ae * wt;
                        jbW += wt;
                    }
                }
            }
            float3 ambRaw = ambSum * 0.125;
            float ambLum = dot(ambRaw, float3(.25, .5, .25));
            float3 fillRaw = lerp(ambLum.xxx, ambRaw, 0.32) * 0.78;
            if (jbW > 0.12) {
                float3 jbRaw = (jbSum / jbW) * 0.92;
                float jbc = saturate(jbW * 0.90);
                fillRaw = lerp(fillRaw, jbRaw, jbc);
            }
            ambPart = fillRaw * (1.0 - detailW);
        }
        delta = (detailPart + ambPart) * (editGain * ageWeight);
    }
#else
    float conf=saturate(3.5*total)*best;
    float3 delta=sum*(reserved?1:1.35)/(total+1e-6);
#endif
#if !defined(HEXEN_LIVE) && !defined(HEXEN_SYNC_DRAW)
    float lum=dot(delta,float3(.25,.5,.25));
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
#ifdef HEXEN_SYNC_DRAW
            int2 hc=clamp(int2(floor(coord+.5)),0,grid-1);
            int hyOff=(viewPad.x&1)?0:grid1.y;
            float3 hcL=currentProxy.Load(int3(int2(max(0,hc.x-hstep.x),hc.y+hyOff),0)).rgb;
            float3 hcR=currentProxy.Load(int3(int2(min(grid.x-1,hc.x+hstep.x),hc.y+hyOff),0)).rgb;
            float3 hcU=currentProxy.Load(int3(int2(hc.x,max(0,hc.y-hstep.y)+hyOff),0)).rgb;
            float3 hcD=currentProxy.Load(int3(int2(hc.x,min(grid.y-1,hc.y+hstep.y)+hyOff),0)).rgb;
#elif defined(HEXEN_ASYNC_VK)
            int2 hc=cell;
            float3 hcL=currentAt(int2(max(0,hc.x-hstep.x),hc.y));
            float3 hcR=currentAt(int2(min(grid.x-1,hc.x+hstep.x),hc.y));
            float3 hcU=currentAt(int2(hc.x,max(0,hc.y-hstep.y)));
            float3 hcD=currentAt(int2(hc.x,min(grid.y-1,hc.y+hstep.y)));
#else
            int2 hc=cell;
            int hyOff=(viewPad.x&1)?0:grid1.y;
            float3 hcL=currentProxy.Load(int3(int2(max(0,hc.x-hstep.x),hc.y+hyOff),0)).rgb;
            float3 hcR=currentProxy.Load(int3(int2(min(grid.x-1,hc.x+hstep.x),hc.y+hyOff),0)).rgb;
            float3 hcU=currentProxy.Load(int3(int2(hc.x,max(0,hc.y-hstep.y)+hyOff),0)).rgb;
            float3 hcD=currentProxy.Load(int3(int2(hc.x,min(grid.y-1,hc.y+hstep.y)+hyOff),0)).rgb;
#endif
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
#ifdef HEXEN_ASYNC_VK
                float3 hcUL=currentAt(int2(max(0,hc.x-dstep.x),max(0,hc.y-dstep.y)));
                float3 hcDR=currentAt(int2(min(grid.x-1,hc.x+dstep.x),min(grid.y-1,hc.y+dstep.y)));
                float3 hcUR=currentAt(int2(min(grid.x-1,hc.x+dstep.x),max(0,hc.y-dstep.y)));
                float3 hcDL=currentAt(int2(max(0,hc.x-dstep.x),min(grid.y-1,hc.y+dstep.y)));
                float3 hcL1=currentAt(int2(max(0,hc.x-1),hc.y));
                float3 hcR1=currentAt(int2(min(grid.x-1,hc.x+1),hc.y));
                float3 hcU1=currentAt(int2(hc.x,max(0,hc.y-1)));
                float3 hcD1=currentAt(int2(hc.x,min(grid.y-1,hc.y+1)));
#else
                float3 hcUL=currentProxy.Load(int3(int2(max(0,hc.x-dstep.x),max(0,hc.y-dstep.y)+hyOff),0)).rgb;
                float3 hcDR=currentProxy.Load(int3(int2(min(grid.x-1,hc.x+dstep.x),min(grid.y-1,hc.y+dstep.y)+hyOff),0)).rgb;
                float3 hcUR=currentProxy.Load(int3(int2(min(grid.x-1,hc.x+dstep.x),max(0,hc.y-dstep.y)+hyOff),0)).rgb;
                float3 hcDL=currentProxy.Load(int3(int2(max(0,hc.x-dstep.x),min(grid.y-1,hc.y+dstep.y)+hyOff),0)).rgb;
                float3 hcL1=currentProxy.Load(int3(int2(max(0,hc.x-1),hc.y+hyOff),0)).rgb;
                float3 hcR1=currentProxy.Load(int3(int2(min(grid.x-1,hc.x+1),hc.y+hyOff),0)).rgb;
                float3 hcU1=currentProxy.Load(int3(int2(hc.x,max(0,hc.y-1)+hyOff),0)).rgb;
                float3 hcD1=currentProxy.Load(int3(int2(hc.x,min(grid.y-1,hc.y+1)+hyOff),0)).rgb;
#endif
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
    int xray=(regional>>6)&3;
    [branch] if(xray==1) {
        if(hdrMode) {
            float3 xd=(relit-base)/max(white,1e-4);
            relit=clamp(.214+xd*4.,0.,1.5)*white;
        } else {
            relit=saturate((128./255.)+(relit-base)*4.);
        }
    } else if(xray==2) {
        if(hdrMode) {
            float invW=1./max(white,1e-4);
            float sil=clamp(dot(base,float3(.2126,.7152,.0722))*invW*.08,0.,.40);
            float dl=dot(relit-base,float3(.25,.50,.25))*invW;
            float ao=saturate(-dl*8.), bn=saturate(dl*8.);
            relit=(sil.xxx+ao*float3(.03,.55,1.)+bn*float3(1.,.45,.04))*white;
        } else {
            float sil=.22*dot(base,float3(.299,.587,.114));
            float dl=dot(relit-base,float3(.25,.50,.25))*(255./16.);
            float ao=saturate(-dl), bn=saturate(dl);
            relit=saturate(sil.xxx+ao*float3(25./255.,190./255.,1.)+bn*float3(1.,175./255.,30./255.));
        }
    }
#endif
    return action==7 ? float4(relit,1) : float4(relit-base,0);
}
#ifdef HEXEN_ASYNC_VK
#ifndef HEXEN_VK_FRAGMENT
#ifndef HEXEN_VK_CAPTURE
[numthreads(8,8,1)]
void vkProxy(uint3 tid:SV_DispatchThreadID) {
    int2 p=int2(tid.xy);
    if(p.x<max(grid1.x,grid2.x) && p.y<grid1.y+grid2.y)
        proxyBytes.Store2(proxyIndex(p),packPixel(proxy(p)));
}
#endif
[numthreads(8,8,1)]
void vkFlow(uint3 tid:SV_DispatchThreadID) {
    int2 p=int2(tid.xy);
    if(all(p*16<grid2)) flowBytes.Store2(flowIndex(p),packPixel(refineMotion(p)));
}
#else
#ifdef HEXEN_VK_HISTORY
void vkFragment(float4 pos:SV_Position, out float4 display:SV_Target0, out float4 history:SV_Target1
#ifdef HEXEN_VK_PAIR
                , out float4 original:SV_Target2
#endif
                ) {
#ifdef HEXEN_VK_PAIR
    original=float4(sourceAt(int2(pos.xy)+origin).rgb,1);
#endif
    int2 p=int2(pos.xy);
    if(action==0) display=float4(sourceAt(p+origin).rgb,1);
    else display=reconstruct(p);
    history=display;
}
#else
float4 vkFragment(float4 pos:SV_Position):SV_Target {
    int2 p=int2(pos.xy);
    if(action==0) return float4(sourceAt(p+origin).rgb,1);
    return reconstruct(p);
}
#endif
#endif
#if !defined(HEXEN_VK_FRAGMENT) && !defined(HEXEN_VK_CAPTURE)
[numthreads(8,8,1)]
void vkResolve(uint3 tid:SV_DispatchThreadID) {
    int2 p=int2(tid.xy);
    if(any(p>=sourceSize)) return;
    if(action==0) frameOut[p]=float4(sourceAt(p+origin).rgb,1);
    else frameOut[p]=reconstruct(p);
}
#endif
#else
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
#ifdef HEXEN_SLIP
    // Reevaluate the finished correction at the projected address. The same
    // source, guide, residual field and edit stay bound until this draw retires.
    if(viewPad.y!=0 && !(viewPad.y&32768)) {
        int2 shift=int2((viewPad.y>>16)&31,(viewPad.y>>21)&31)-8;
        int2 q=p-shift;
        if(all(q>=0) && all(q<sourceSize)) {
            int2 a=p*int2(5,3)/sourceSize;
            int2 b=q*int2(5,3)/sourceSize;
            int bits=(1<<(a.x+5*a.y))|(1<<(b.x+5*b.y));
            if((viewPad.y&bits)==bits) p=q;
        }
    }
#endif
    if(p.y>=outputSize.y) return 0;
#ifndef HEXEN_SYNC_DRAW
    if(action==1) return proxy(p);
    if(action==2) return refineMotion(p);
#endif
#ifndef HEXEN_SLIP_CAMERA
    if(action==0) return float4(image.Load(int3(p+origin,0)).rgb,1);
#endif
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
[numthreads(8,8,1)]
void csFlow(uint3 id:SV_DispatchThreadID) {
    if (any(id.xy>=uint2(outputSize))) return;
    compactOutput[id.xy]=refineMotion(int2(id.xy));
}
#ifdef HEXEN_FLOW_CATCHUP
ByteAddressBuffer stepTiles0 : register(t6);
ByteAddressBuffer stepTiles1 : register(t7);
ByteAddressBuffer stepTiles2 : register(t8);
ByteAddressBuffer stepTiles3 : register(t9);
int signExt8Step(uint v) {
    int s = int(v & 0xFFu);
    return (s >= 128) ? (s - 256) : s;
}
[numthreads(8,8,1)]
void csFlowCatchup(uint3 id:SV_DispatchThreadID) {
    int2 tile = int2(id.xy);
    if (any(tile >= outputSize)) return;
    const bool flow8x8 = ((regional & 256) != 0);
    const int kTile = flow8x8 ? 8 : 16;
    const int kHalfTile = flow8x8 ? 4 : 8;
    const int kStep = flow8x8 ? 3 : 6;
    int2 center = min(tile * kTile + kHalfTile, grid2 - (kStep + 1));
    int2 prior = int2(round(displacement));
    int yOff = (viewPad.x & 1) ? 0 : grid1.y;
    bool stepGuided = ((viewPad.x & 4) != 0);

    float3 nowP[9];
    int2 samplePos[9];
    [unroll] for (int j = 0; j < 9; ++j) {
        int2 p = clamp(center + int2(j % 3 - 1, j / 3 - 1) * kStep, 0, grid2 - 1);
        samplePos[j] = p;
        nowP[j] = currentProxy.Load(int3(p + int2(0, yOff), 0)).rgb;
    }

    // Evaluate (0,0) first: instant still/HUD short-circuit for every mode!
    float initial = 0;
    [unroll] for (int j = 0; j < 9; ++j) {
        int2 gp = samplePos[j] - prior;
        float4 ref = (all(gp >= 0) && all(gp < grid2)) ? guides.Load(int3(gp, 0)) : float4(0, 0, 0, 0);
        float err = dot(abs(nowP[j] - ref.rgb), float3(1, 1, 1));
        initial += ref.a > .5 ? min(.25, err) : .25;
    }
    if (initial < .05) {
        compactOutput[tile] = float4(0, 0, 0, 0);
        return;
    }

    int stepCount = clamp(viewPad.y, 0, 4);
    bool stepOk = false;
    bool subHasZero = false;
    int2 stepDelta = int2(0, 0);
    if (stepCount > 0) {
        int stepCols = (grid2.x + 7) / 8;
        int stepRows = (grid2.y + 7) / 8;
        int2 pos = center;
        stepOk = true;

        uint bestP0 = 0u;
        uint bestC0 = 0xFFFFFFFFu;
        if (flow8x8) {
            // r40 Step 3: 1:1 with the 8x8 short-step grid (zero sub-tile straddling!).
            int2 st0 = clamp(tile, int2(0, 0), int2(stepCols - 1, stepRows - 1));
            bestP0 = stepTiles0.Load(uint(st0.y * stepCols + st0.x) * 4u);
            bestC0 = (((bestP0 >> 16u) & 1u) != 0u) ? ((bestP0 >> 17u) & 0x7FFFu) : 0xFFFFFFFFu;
        } else {
            int2 subBase = clamp(tile * 2, int2(0, 0), int2(stepCols - 1, stepRows - 1));
            [unroll] for (int sy = 0; sy < 2; ++sy) {
                int ry = min(subBase.y + sy, stepRows - 1);
                [unroll] for (int sx = 0; sx < 2; ++sx) {
                    int rx = min(subBase.x + sx, stepCols - 1);
                    uint p = stepTiles0.Load(uint(ry * stepCols + rx) * 4u);
                    if (((p >> 16u) & 1u) != 0u) {
                        if ((p & 0xFFFFu) == 0u) subHasZero = true;
                        uint c = (p >> 17u) & 0x7FFFu;
                        if (c < bestC0) { bestC0 = c; bestP0 = p; }
                    }
                }
            }
        }
        if (bestC0 == 0xFFFFFFFFu) {
            stepOk = false;
        } else {
            int2 v0 = int2(signExt8Step(bestP0), signExt8Step(bestP0 >> 8u));
            pos -= v0;
            if (any(pos < 0) || any(pos >= grid2)) stepOk = false;
        }

        if (stepOk && stepCount >= 2) {
            int2 st1 = clamp(pos / 8, int2(0, 0), int2(stepCols - 1, stepRows - 1));
            uint p1 = stepTiles1.Load(uint(st1.y * stepCols + st1.x) * 4u);
            if (((p1 >> 16u) & 1u) == 0u) {
                stepOk = false;
            } else {
                int2 v1 = int2(signExt8Step(p1), signExt8Step(p1 >> 8u));
                pos -= v1;
                if (any(pos < 0) || any(pos >= grid2)) stepOk = false;
            }
        }
        if (stepOk && stepCount >= 3) {
            int2 st2 = clamp(pos / 8, int2(0, 0), int2(stepCols - 1, stepRows - 1));
            uint p2 = stepTiles2.Load(uint(st2.y * stepCols + st2.x) * 4u);
            if (((p2 >> 16u) & 1u) == 0u) {
                stepOk = false;
            } else {
                int2 v2 = int2(signExt8Step(p2), signExt8Step(p2 >> 8u));
                pos -= v2;
                if (any(pos < 0) || any(pos >= grid2)) stepOk = false;
            }
        }
        if (stepOk && stepCount >= 4) {
            int2 st3 = clamp(pos / 8, int2(0, 0), int2(stepCols - 1, stepRows - 1));
            uint p3 = stepTiles3.Load(uint(st3.y * stepCols + st3.x) * 4u);
            if (((p3 >> 16u) & 1u) == 0u) {
                stepOk = false;
            } else {
                int2 v3 = int2(signExt8Step(p3), signExt8Step(p3 >> 8u));
                pos -= v3;
                if (any(pos < 0) || any(pos >= grid2)) stepOk = false;
            }
        }
        stepDelta = center - pos;
    }

    // r39/r40 Direct Step-Guided Flow fast path (+-1 around verified GPU stepDelta, 9 cands vs 106;
    // still-safe sub-tile/zero-step veto + 0.77*initial / 0.020 margin matching Vulkan Apex).
    if (stepGuided && stepOk) {
        if (subHasZero || (stepDelta.x == 0 && stepDelta.y == 0)) {
            compactOutput[tile] = float4(0, 0, 0, 0);
            return;
        }
        float best = initial;
        int2 chosen = int2(0, 0);
        [loop] for (uint k = 0u; k < 9u; ++k) {
            int2 d2 = int2(int(k % 3u) - 1, int(k / 3u) - 1);
            int2 d = stepDelta + d2;
            if (d.x == 0 && d.y == 0) continue;
            float cost = 0;
            [unroll] for (int j = 0; j < 9; ++j) {
                int2 gp = samplePos[j] - prior - d;
                float4 ref = (all(gp >= 0) && all(gp < grid2)) ? guides.Load(int3(gp, 0)) : float4(0, 0, 0, 0);
                float err = dot(abs(nowP[j] - ref.rgb), float3(1, 1, 1));
                cost += ref.a > .5 ? min(.25, err) : .25;
            }
            cost += .008 * dot(abs(float2(d2)), float2(1, 1));
            if (cost < best) { best = cost; chosen = d; }
        }
        float req = min(initial * .77, initial - .020);
        if ((chosen.x != 0 || chosen.y != 0) && best < req && best < 1.15) {
            compactOutput[tile] = float4(float2(prior + chosen) - displacement, 0, 0);
        } else {
            compactOutput[tile] = float4(0, 0, 0, 0);
        }
        return;
    }

    float best = initial, runner = 1e5;
    int2 chosen = int2(0, 0);
#ifdef HEXEN_WIDE_REFINE
    const int kCount = 289;
    const int kSpan = 17;
    const int kHalf = 8;
    const int kZeroIdx = 144;
#else
    const int kCount = 81;
    const int kSpan = 9;
    const int kHalf = 4;
    const int kZeroIdx = 40;
#endif

    [loop] for (int i = 0; i < kCount; ++i) {
        if (i == kZeroIdx) continue;
        int2 d = int2(i % kSpan - kHalf, i / kSpan - kHalf);
        float cost = 0;
        [unroll] for (int j = 0; j < 9; ++j) {
            int2 gp = samplePos[j] - prior - d;
            float4 ref = (all(gp >= 0) && all(gp < grid2)) ? guides.Load(int3(gp, 0)) : float4(0, 0, 0, 0);
            float err = dot(abs(nowP[j] - ref.rgb), float3(1, 1, 1));
            cost += ref.a > .5 ? min(.25, err) : .25;
        }
        cost += .012 * dot(abs(float2(d)), float2(1, 1));
        if (cost < best) { runner = best; best = cost; chosen = d; }
        else runner = min(runner, cost);
    }

    const int cRad = 2;
    const int minMag = max(0, kHalf - cRad);
    if (!stepGuided && stepOk && (abs(stepDelta.x) > minMag || abs(stepDelta.y) > minMag)) {
        [loop] for (uint k = 0u; k < 25u; ++k) {
            int2 d2 = int2(int(k % 5u) - 2, int(k / 5u) - 2);
            int2 d = stepDelta + d2;
            if (abs(d.x) <= kHalf && abs(d.y) <= kHalf) continue;
            float cost = 0;
            [unroll] for (int j = 0; j < 9; ++j) {
                int2 gp = samplePos[j] - prior - d;
                float4 ref = (all(gp >= 0) && all(gp < grid2)) ? guides.Load(int3(gp, 0)) : float4(0, 0, 0, 0);
                float err = dot(abs(nowP[j] - ref.rgb), float3(1, 1, 1));
                cost += ref.a > .5 ? min(.25, err) : .25;
            }
            cost += .012 * dot(abs(float2(d2)), float2(1, 1));
            if (cost < best) { runner = best; best = cost; chosen = d; }
            else runner = min(runner, cost);
        }
    }

    if (best >= .77 * initial || best > .82 || runner - best < .020) {
        compactOutput[tile] = float4(0, 0, 0, 0);
    } else {
        compactOutput[tile] = float4(float2(prior + chosen) - displacement, 0, 0);
    }
}
#endif
#endif
#endif
#endif
)lab";

}
