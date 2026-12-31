#pragma once

// Standalone DX12 HLSL (SM 5.0) inline 3-level SAD short-step motion engine.
// Zero vendor extensions: runs on any D3D12 GPU (Adreno X2-90, Adreno X1-85, WARP)
// with 100% bit-exact parity against hexen::flow_steps::CpuShortStepMatcher (native/flow_steps.hpp)
// and Vulkan vk_flow_steps.hpp.
//
// r39 V2 optimizations (~2.15-2.25x faster on Adreno X2-90, ~0.19-0.21 ms at peak clock):
//   - R8_UNORM luma pyramids + Static Point Sampler + 2x2 GatherRed (4x fewer texture ops)
//   - Zero steady-state ZeroSum dispatch (csStepPyr self-clears curSlot sum after reading)
//   - Zero ExecuteIndirect dispatches & zero adj_ pyramid textures/barriers
//     (inline bit-exact brightness adjustment from prevL0 on rare |meanDiff|>2 frames)
//   - MatchH: deduplicated sQ[0..3] + cooperatively loaded groupshared 14x14 Part 3
//   - MatchF: 2D 4x4 tile blocks [4,4,4], 4 threads/tile, double-buffered sTileSad (1 barrier/cand),
//     workgroup sMaxN0 & sAnyActive early exit, mathematically bit-exact (0,0)<=1 early-out

#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace dx12_flow_steps {

using Microsoft::WRL::ComPtr;

inline constexpr char kStepShaders[] = R"hlsl(
cbuffer StepPC : register(b0) {
    int p0;
    int p1;
    int p2;
    int p3;
    int p4;
    uint p5;
    uint p6;
    uint p7;
};

// Meta RWByteAddressBuffer / ByteAddressBuffer layout (bytes):
//   0..15  : lumaSum[4]
//   16..31 : meanLuma[4]
//   32     : adjActive
//   36     : adjRatioMode
//   40     : adjScaleQ8
//   44     : adjDelta (int)

#ifdef STEP_ZERO_ALL
RWByteAddressBuffer metaRW : register(u0);
[numthreads(1, 1, 1)]
void csStepZeroAll(uint3 tid : SV_DispatchThreadID) {
    metaRW.Store4(0u, uint4(0u, 0u, 0u, 0u));
}
#endif

#ifdef STEP_LUMA
Texture2D<float4> srcCompact : register(t0);
RWTexture2D<unorm float> dstL0 : register(u0);
RWByteAddressBuffer metaRW : register(u1);

groupshared uint sSum;

[numthreads(8, 8, 1)]
void csStepLuma(uint3 gid : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    if (gi == 0u) sSum = 0u;
    GroupMemoryBarrierWithGroupSync();

    int width = p0;
    int height = p1;
    int pad = p2;
    int yOffset = p3;
    uint curSlot = p5 & 3u;

    int gx = int(gid.x);
    int gy = int(gid.y);
    int outW = width + 2 * pad;
    int outH = height + 2 * pad;
    if (gx < outW && gy < outH) {
        int ix = gx - pad;
        int iy = gy - pad;
        bool inside = (ix >= 0 && ix < width && iy >= 0 && iy < height);
        int sx = clamp(ix, 0, width - 1);
        int sy = clamp(iy, 0, height - 1);

        float3 rgb = srcCompact.Load(int3(sx, sy + yOffset, 0)).rgb;
        float3 c = saturate(rgb);
        uint r8 = min(255u, uint(c.r * 255.0 + 0.5));
        uint g8 = min(255u, uint(c.g * 255.0 + 0.5));
        uint b8 = min(255u, uint(c.b * 255.0 + 0.5));
        uint y8 = (77u * r8 + 150u * g8 + 29u * b8 + 128u) >> 8u;
        dstL0[uint2(gx, gy)] = float(y8) * (1.0 / 255.0);
        if (inside) {
            uint dummy;
            InterlockedAdd(sSum, y8, dummy);
        }
    }

    GroupMemoryBarrierWithGroupSync();
    if (gi == 0u && sSum != 0u) {
        uint dummy;
        metaRW.InterlockedAdd(curSlot * 4u, sSum, dummy);
    }
}
#endif

#ifdef STEP_PYR
Texture2D<float> srcTex : register(t0);
SamplerState sPoint : register(s0);
RWTexture2D<unorm float> dstTex : register(u0);
RWByteAddressBuffer metaRW : register(u1);

[numthreads(8, 8, 1)]
void csStepPyr(uint3 gid : SV_DispatchThreadID) {
    int srcW = p0;
    int srcH = p1;
    int srcPad = p2;
    int dstW = p3;
    int dstH = p4;
    int dstPad = int(p5);
    uint curSlot = p6 & 3u;
    uint prevSlot = (p6 >> 8u) & 3u;
    uint flags = p7;

    int gx = int(gid.x);
    int gy = int(gid.y);

    if ((flags & 1u) != 0u && gx == 0 && gy == 0) {
        uint pixCnt = max(1u, uint(srcW) * uint(srcH));
        uint sumCur = metaRW.Load(curSlot * 4u);
        metaRW.Store(curSlot * 4u, 0u); // self-clear for next ring wrap
        uint meanCur = sumCur / pixCnt;
        metaRW.Store(16u + curSlot * 4u, meanCur);

        uint isAdj = 0u;
        uint ratioMode = 0u;
        uint scaleQ8 = 256u;
        int delta = 0;
        if ((flags & 2u) != 0u) {
            uint meanPrev = metaRW.Load(16u + prevSlot * 4u);
            int diff = int(meanCur) - int(meanPrev);
            if (diff < -2 || diff > 2) {
                isAdj = 1u;
                delta = diff;
                if (meanPrev >= 8u && meanCur >= 8u) {
                    ratioMode = 1u;
                    uint q8 = (meanCur * 256u + (meanPrev >> 1u)) / meanPrev;
                    scaleQ8 = clamp(q8, 128u, 512u);
                }
            }
        }
        metaRW.Store(32u, isAdj);
        metaRW.Store(36u, ratioMode);
        metaRW.Store(40u, scaleQ8);
        metaRW.Store(44u, asuint(delta));
    }

    int outW = dstW + 2 * dstPad;
    int outH = dstH + 2 * dstPad;
    if (gx >= outW || gy >= outH) return;

    int ox = clamp(gx - dstPad, 0, dstW - 1);
    int oy = clamp(gy - dstPad, 0, dstH - 1);
    // Border padding in srcTex replicates (srcW-1, srcH-1), so 2x2 GatherRed is bit-exact even for odd dims.
    float2 invSrc = float2(1.0 / float(srcW + 2 * srcPad), 1.0 / float(srcH + 2 * srcPad));
    float2 uv = (float2(float(ox * 2 + srcPad), float(oy * 2 + srcPad)) + 1.0) * invSrc;
    uint4 u4 = uint4(srcTex.GatherRed(sPoint, uv) * 255.0 + 0.5);
    uint avg = (u4.x + u4.y + u4.z + u4.w + 2u) >> 2u;
    dstTex[uint2(gx, gy)] = float(avg) * (1.0 / 255.0);
}
#endif

#ifdef STEP_PYR_RO
Texture2D<float> srcTex : register(t0);
SamplerState sPoint : register(s0);
RWTexture2D<unorm float> dstTex : register(u0);

[numthreads(8, 8, 1)]
void csStepPyrRo(uint3 gid : SV_DispatchThreadID) {
    int srcW = p0;
    int srcH = p1;
    int srcPad = p2;
    int dstW = p3;
    int dstH = p4;
    int dstPad = int(p5);

    int gx = int(gid.x);
    int gy = int(gid.y);
    int outW = dstW + 2 * dstPad;
    int outH = dstH + 2 * dstPad;
    if (gx >= outW || gy >= outH) return;

    int ox = clamp(gx - dstPad, 0, dstW - 1);
    int oy = clamp(gy - dstPad, 0, dstH - 1);
    float2 invSrc = float2(1.0 / float(srcW + 2 * srcPad), 1.0 / float(srcH + 2 * srcPad));
    float2 uv = (float2(float(ox * 2 + srcPad), float(oy * 2 + srcPad)) + 1.0) * invSrc;
    uint4 u4 = uint4(srcTex.GatherRed(sPoint, uv) * 255.0 + 0.5);
    uint avg = (u4.x + u4.y + u4.z + u4.w + 2u) >> 2u;
    dstTex[uint2(gx, gy)] = float(avg) * (1.0 / 255.0);
}
#endif

#ifdef STEP_MATCH_Q
Texture2D<float> curTex : register(t0);
Texture2D<float> prevTex : register(t1);
Texture2D<float> prevL0Tex : register(t2);
SamplerState sPoint : register(s0);
ByteAddressBuffer metaRO : register(t3);
RWByteAddressBuffer qOut : register(u0);

groupshared uint sCur[64];
groupshared uint sRef[480]; // 20 rows x 24 cols
groupshared uint sBest[64];

uint4 bright4(uint4 pv, uint ratioMode, uint scaleQ8, int delta) {
    if (ratioMode != 0u) return min(255u, (pv * scaleQ8 + 128u) >> 8u);
    return uint4(clamp(int4(pv) + delta, 0, 255));
}

uint adjL1Pix(int ox1, int oy1, int w1, int h1, int pad0, float2 invL0,
              uint ratioMode, uint scaleQ8, int delta) {
    int cx1 = clamp(ox1, 0, w1 - 1);
    int cy1 = clamp(oy1, 0, h1 - 1);
    float2 uv = (float2(float(cx1 * 2 + pad0), float(cy1 * 2 + pad0)) + 1.0) * invL0;
    uint4 u4 = uint4(prevL0Tex.GatherRed(sPoint, uv) * 255.0 + 0.5);
    uint4 b4 = bright4(u4, ratioMode, scaleQ8, delta);
    return (b4.x + b4.y + b4.z + b4.w + 2u) >> 2u;
}

uint adjL2Pix(int rx, int ry, int pad2, int w2, int h2, int w1, int h1, int pad0, float2 invL0,
              uint ratioMode, uint scaleQ8, int delta) {
    int ox2 = clamp(rx - pad2, 0, w2 - 1);
    int oy2 = clamp(ry - pad2, 0, h2 - 1);
    int x10 = ox2 * 2, x11 = min(w1 - 1, x10 + 1);
    int y10 = oy2 * 2, y11 = min(h1 - 1, y10 + 1);
    uint a = adjL1Pix(x10, y10, w1, h1, pad0, invL0, ratioMode, scaleQ8, delta);
    uint b = adjL1Pix(x11, y10, w1, h1, pad0, invL0, ratioMode, scaleQ8, delta);
    uint c = adjL1Pix(x10, y11, w1, h1, pad0, invL0, ratioMode, scaleQ8, delta);
    uint d = adjL1Pix(x11, y11, w1, h1, pad0, invL0, ratioMode, scaleQ8, delta);
    return (a + b + c + d + 2u) >> 2u;
}

[numthreads(64, 1, 1)]
void csStepMatchQ(uint3 groupId : SV_GroupID, uint tid : SV_GroupIndex) {
    uint tx = groupId.x;
    uint ty = groupId.y;
    uint c2 = uint(p0);
    uint r2 = uint(p1);
    int pad2 = p2;
    int w2 = p3 & 0xFFFF;
    int h2 = (p3 >> 16) & 0xFFFF;
    int w1 = p4 & 0xFFFF;
    int h1 = (p4 >> 16) & 0xFFFF;
    int pad0 = int(p5 & 0xFFFFu);
    int w0 = int((p5 >> 16u) & 0xFFFFu);
    int h0 = int(p6 & 0xFFFFu);
    if (tx >= c2 || ty >= r2) return;

    float2 invL2 = float2(1.0 / float(w2 + 2 * pad2), 1.0 / float(h2 + 2 * pad2));
    int2 tcoord = int2(int(tx * 8u) + pad2, int(ty * 8u) + pad2);
    bool useAdj = (metaRO.Load(32u) != 0u);

    if (tid < 16u) {
        uint qx = (tid & 3u) * 2u;
        uint qy = (tid >> 2u) * 2u;
        float2 uv = (float2(float(tcoord.x + int(qx)), float(tcoord.y + int(qy))) + 1.0) * invL2;
        uint4 g = uint4(curTex.GatherRed(sPoint, uv) * 255.0 + 0.5);
        sCur[qy * 8u + qx] = g.w;
        sCur[qy * 8u + qx + 1u] = g.z;
        sCur[(qy + 1u) * 8u + qx] = g.x;
        sCur[(qy + 1u) * 8u + qx + 1u] = g.y;
    }

    int2 rBase = tcoord - int2(8, 6);
    if (!useAdj) {
        for (uint q = tid; q < 120u; q += 64u) {
            uint qy = q / 12u;
            uint qx = q - qy * 12u;
            float2 uv = (float2(float(rBase.x + int(qx * 2u)), float(rBase.y + int(qy * 2u))) + 1.0) * invL2;
            uint4 g = uint4(prevTex.GatherRed(sPoint, uv) * 255.0 + 0.5);
            uint r0 = (qy * 2u) * 24u + qx * 2u;
            uint r1 = r0 + 24u;
            sRef[r0] = g.w; sRef[r0 + 1u] = g.z;
            sRef[r1] = g.x; sRef[r1 + 1u] = g.y;
        }
    } else {
        uint ratioMode = metaRO.Load(36u);
        uint scaleQ8 = metaRO.Load(40u);
        int delta = asint(metaRO.Load(44u));
        float2 invL0 = float2(1.0 / float(w0 + 2 * pad0), 1.0 / float(h0 + 2 * pad0));
        for (uint k = tid; k < 480u; k += 64u) {
            uint ry = k / 24u;
            uint rx = k - ry * 24u;
            sRef[k] = adjL2Pix(rBase.x + int(rx), rBase.y + int(ry), pad2, w2, h2, w1, h1, pad0, invL0, ratioMode, scaleQ8, delta);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    uint bestKey = 0xFFFFFFFFu;
    for (uint j = tid; j < 221u; j += 64u) {
        int dx = int(j % 17u) - 8;
        int dy = int(j / 17u) - 6;
        uint rOffY = uint(6 - dy);
        uint rOffX = uint(8 - dx);
        uint sad = 0u;
        [unroll] for (uint py = 0u; py < 8u; ++py) {
            uint cRow = py * 8u;
            uint rRow = (rOffY + py) * 24u + rOffX;
            [unroll] for (uint px = 0u; px < 8u; ++px) {
                sad += uint(abs(int(sCur[cRow + px]) - int(sRef[rRow + px])));
            }
        }
        uint cost = sad + 2u * uint(abs(dx) + abs(dy));
        uint key = (cost << 8u) | j;
        if (key < bestKey) bestKey = key;
    }

    sBest[tid] = bestKey;
    GroupMemoryBarrierWithGroupSync();
    if (tid < 32u) sBest[tid] = min(sBest[tid], sBest[tid + 32u]);
    GroupMemoryBarrierWithGroupSync();
    if (tid < 16u) sBest[tid] = min(sBest[tid], sBest[tid + 16u]);
    GroupMemoryBarrierWithGroupSync();
    if (tid < 8u)  sBest[tid] = min(sBest[tid], sBest[tid + 8u]);
    GroupMemoryBarrierWithGroupSync();
    if (tid < 4u)  sBest[tid] = min(sBest[tid], sBest[tid + 4u]);
    GroupMemoryBarrierWithGroupSync();
    if (tid == 0u) {
        uint bk = min(min(sBest[0], sBest[1]), min(sBest[2], sBest[3]));
        uint j = bk & 0xFFu;
        int bestDx = int(j % 17u) - 8;
        int bestDy = int(j / 17u) - 6;
        uint ux = uint(bestDx) & 0xFFu;
        uint uy = uint(bestDy) & 0xFFu;
        qOut.Store((ty * c2 + tx) * 4u, ux | (uy << 8u));
    }
}
#endif

#ifdef STEP_MATCH_H
Texture2D<float> curTex : register(t0);
Texture2D<float> prevTex : register(t1);
Texture2D<float> prevL0Tex : register(t2);
SamplerState sPoint : register(s0);
ByteAddressBuffer metaRO : register(t3);
ByteAddressBuffer qIn : register(t4);
ByteAddressBuffer lastIn : register(t5);
RWByteAddressBuffer hOut : register(u0);

groupshared uint sCur[64];
groupshared uint sRef0[256]; // 16x16 for Part 1, reused as 14x14 (196) for Part 3
groupshared uint sQ[4];
groupshared uint sLast;
groupshared uint sBest[64];

int signExt8(uint v) {
    int s = int(v & 0xFFu);
    return (s >= 128) ? (s - 256) : s;
}

uint4 bright4(uint4 pv, uint ratioMode, uint scaleQ8, int delta) {
    if (ratioMode != 0u) return min(255u, (pv * scaleQ8 + 128u) >> 8u);
    return uint4(clamp(int4(pv) + delta, 0, 255));
}

uint adjL1Pix(int rx, int ry, int pad1, int w1, int h1, int pad0, float2 invL0,
              uint ratioMode, uint scaleQ8, int delta) {
    int ox1 = clamp(rx - pad1, 0, w1 - 1);
    int oy1 = clamp(ry - pad1, 0, h1 - 1);
    float2 uv = (float2(float(ox1 * 2 + pad0), float(oy1 * 2 + pad0)) + 1.0) * invL0;
    uint4 u4 = uint4(prevL0Tex.GatherRed(sPoint, uv) * 255.0 + 0.5);
    uint4 b4 = bright4(u4, ratioMode, scaleQ8, delta);
    return (b4.x + b4.y + b4.z + b4.w + 2u) >> 2u;
}

uint sadTex8x8H(int2 rcoord, bool useAdj, float2 invL1, int pad1, int w1, int h1, int pad0, float2 invL0,
                uint ratioMode, uint scaleQ8, int delta) {
    if (!useAdj) {
        float sad = 0.0;
        [unroll] for (uint qy = 0u; qy < 4u; ++qy) {
            uint row0 = (qy * 2u) * 8u;
            uint row1 = row0 + 8u;
            [unroll] for (uint qx = 0u; qx < 4u; ++qx) {
                float2 uv = (float2(float(rcoord.x + int(qx * 2u)), float(rcoord.y + int(qy * 2u))) + 1.0) * invL1;
                float4 g = prevTex.GatherRed(sPoint, uv) * 255.0;
                float4 c = float4(
                    float(sCur[row1 + qx * 2u]),
                    float(sCur[row1 + qx * 2u + 1u]),
                    float(sCur[row0 + qx * 2u + 1u]),
                    float(sCur[row0 + qx * 2u])
                );
                sad += dot(abs(c - g), float4(1.0, 1.0, 1.0, 1.0));
            }
        }
        return uint(sad + 0.5);
    } else {
        uint sad = 0u;
        [loop] for (uint py = 0u; py < 8u; ++py) {
            uint cRow = py * 8u;
            int ry = rcoord.y + int(py);
            [unroll] for (uint px = 0u; px < 8u; ++px) {
                uint rv = adjL1Pix(rcoord.x + int(px), ry, pad1, w1, h1, pad0, invL0, ratioMode, scaleQ8, delta);
                sad += uint(abs(int(sCur[cRow + px]) - int(rv)));
            }
        }
        return sad;
    }
}

[numthreads(64, 1, 1)]
void csStepMatchH(uint3 groupId : SV_GroupID, uint tid : SV_GroupIndex) {
    uint tx = groupId.x;
    uint ty = groupId.y;
    uint c1 = uint(p0 & 0xFFFF);
    uint r1 = uint((p0 >> 16) & 0xFFFF);
    uint c2 = uint(p1 & 0xFFFF);
    uint r2 = uint((p1 >> 16) & 0xFFFF);
    uint c0 = uint(p2 & 0xFFFF);
    uint r0 = uint((p2 >> 16) & 0xFFFF);
    int w1 = p3 & 0xFFFF;
    int h1 = (p3 >> 16) & 0xFFFF;
    int w0 = p4 & 0xFFFF;
    int h0 = (p4 >> 16) & 0xFFFF;
    int pad1 = int(p5 & 0xFFFFu);
    int pad0 = int((p5 >> 16u) & 0xFFFFu);
    uint hasLastStep = p6;
    if (tx >= c1 || ty >= r1) return;

    float2 invL1 = float2(1.0 / float(w1 + 2 * pad1), 1.0 / float(h1 + 2 * pad1));
    float2 invL0 = float2(1.0 / float(w0 + 2 * pad0), 1.0 / float(h0 + 2 * pad0));
    int2 tcoord = int2(int(tx * 8u) + pad1, int(ty * 8u) + pad1);
    bool useAdj = (metaRO.Load(32u) != 0u);
    uint ratioMode = useAdj ? metaRO.Load(36u) : 0u;
    uint scaleQ8 = useAdj ? metaRO.Load(40u) : 256u;
    int delta = useAdj ? asint(metaRO.Load(44u)) : 0;

    if (tid < 16u) {
        uint qx = (tid & 3u) * 2u;
        uint qy = (tid >> 2u) * 2u;
        float2 uv = (float2(float(tcoord.x + int(qx)), float(tcoord.y + int(qy))) + 1.0) * invL1;
        uint4 g = uint4(curTex.GatherRed(sPoint, uv) * 255.0 + 0.5);
        sCur[qy * 8u + qx] = g.w;
        sCur[qy * 8u + qx + 1u] = g.z;
        sCur[(qy + 1u) * 8u + qx] = g.x;
        sCur[(qy + 1u) * 8u + qx + 1u] = g.y;
    }
    {
        int2 rBase = tcoord - int2(4, 4);
        if (!useAdj) {
            uint qx = (tid & 7u) * 2u;
            uint qy = (tid >> 3u) * 2u;
            float2 uv = (float2(float(rBase.x + int(qx)), float(rBase.y + int(qy))) + 1.0) * invL1;
            uint4 g = uint4(prevTex.GatherRed(sPoint, uv) * 255.0 + 0.5);
            uint r0i = qy * 16u + qx;
            uint r1i = r0i + 16u;
            sRef0[r0i] = g.w; sRef0[r0i + 1u] = g.z;
            sRef0[r1i] = g.x; sRef0[r1i + 1u] = g.y;
        } else {
            for (uint k = tid; k < 256u; k += 64u) {
                uint ry = k >> 4u;
                uint rx = k & 15u;
                sRef0[k] = adjL1Pix(rBase.x + int(rx), rBase.y + int(ry), pad1, w1, h1, pad0, invL0, ratioMode, scaleQ8, delta);
            }
        }
    }
    if (tid < 4u) {
        int qx0 = clamp((int(tx) - 1) >> 1, 0, int(c2) - 1);
        int qx1 = clamp((int(tx) + 1) >> 1, 0, int(c2) - 1);
        int qy0 = clamp((int(ty) - 1) >> 1, 0, int(r2) - 1);
        int qy1 = clamp((int(ty) + 1) >> 1, 0, int(r2) - 1);
        uint qx = (tid & 1u) ? uint(qx1) : uint(qx0);
        uint qy = (tid & 2u) ? uint(qy1) : uint(qy0);
        sQ[tid] = qIn.Load((qy * c2 + qx) * 4u);
    }
    if (tid == 0u) {
        if (hasLastStep != 0u) {
            uint fx = min(c0 - 1u, tx * 2u);
            uint fy = min(r0 - 1u, ty * 2u);
            sLast = lastIn.Load((fy * c0 + fx) * 4u);
        } else {
            sLast = 0u;
        }
    }
    GroupMemoryBarrierWithGroupSync();

    uint bestKey = 0xFFFFFFFFu;

    // 1. +-4 around (0, 0): orderIdx = 0..80 (100% groupshared)
    for (uint j = tid; j < 81u; j += 64u) {
        int dx = int(j % 9u) - 4;
        int dy = int(j / 9u) - 4;
        uint rOffY = uint(4 - dy);
        uint rOffX = uint(4 - dx);
        uint sad = 0u;
        [unroll] for (uint py = 0u; py < 8u; ++py) {
            uint cRow = py * 8u;
            uint rRow = (rOffY + py) * 16u + rOffX;
            [unroll] for (uint px = 0u; px < 8u; ++px) {
                sad += uint(abs(int(sCur[cRow + px]) - int(sRef0[rRow + px])));
            }
        }
        uint cost = sad + 2u * uint(abs(dx) + abs(dy));
        uint key = (cost << 8u) | j;
        if (key < bestKey) bestKey = key;
    }

    // 2. +-1 around unique quarter results (earlier m<n always wins ties via smaller orderIdx)
    if (tid < 36u) {
        uint n = tid / 9u;
        uint qp = sQ[n];
        bool dup = false;
        if (n >= 1u && qp == sQ[0]) dup = true;
        if (n >= 2u && qp == sQ[1]) dup = true;
        if (n >= 3u && qp == sQ[2]) dup = true;
        if (!dup) {
            uint j = tid - n * 9u;
            int cx = signExt8(qp) * 2;
            int cy = signExt8(qp >> 8u) * 2;
            if (!(cx >= -3 && cx <= 3 && cy >= -3 && cy <= 3)) {
                int dx = cx + int(j % 3u) - 1;
                int dy = cy + int(j / 3u) - 1;
                if (dx >= -20 && dx <= 20 && dy >= -20 && dy <= 20 &&
                    !(dx >= -4 && dx <= 4 && dy >= -4 && dy <= 4)) {
                    uint s = sadTex8x8H(tcoord - int2(dx, dy), useAdj, invL1, pad1, w1, h1, pad0, invL0, ratioMode, scaleQ8, delta);
                    uint cost = s + 2u * uint(abs(dx) + abs(dy));
                    uint key = (cost << 8u) | (81u + tid);
                    if (key < bestKey) bestKey = key;
                }
            }
        }
    }

    // 3. +-3 around last step if accepted && |ldx|+|ldy| > 12 (cooperatively loaded 14x14 SMEM)
    if (hasLastStep != 0u) {
        uint lp = sLast;
        bool lacc = ((lp >> 16u) & 1u) != 0u;
        int ldx = signExt8(lp);
        int ldy = signExt8(lp >> 8u);
        if (lacc && (abs(ldx) + abs(ldy) > 12)) {
            int lhx = (ldx >= 0) ? ((ldx + 1) / 2) : ((ldx - 1) / 2);
            int lhy = (ldy >= 0) ? ((ldy + 1) / 2) : ((ldy - 1) / 2);
            GroupMemoryBarrierWithGroupSync();
            int2 pBase = tcoord - int2(lhx + 3, lhy + 3);
            if (!useAdj) {
                if (tid < 49u) {
                    uint qy = tid / 7u;
                    uint qx = tid - qy * 7u;
                    float2 uv = (float2(float(pBase.x + int(qx * 2u)), float(pBase.y + int(qy * 2u))) + 1.0) * invL1;
                    uint4 g = uint4(prevTex.GatherRed(sPoint, uv) * 255.0 + 0.5);
                    uint r0i = (qy * 2u) * 14u + qx * 2u;
                    uint r1i = r0i + 14u;
                    sRef0[r0i] = g.w; sRef0[r0i + 1u] = g.z;
                    sRef0[r1i] = g.x; sRef0[r1i + 1u] = g.y;
                }
            } else {
                for (uint k = tid; k < 196u; k += 64u) {
                    uint ry = k / 14u;
                    uint rx = k - ry * 14u;
                    sRef0[k] = adjL1Pix(pBase.x + int(rx), pBase.y + int(ry), pad1, w1, h1, pad0, invL0, ratioMode, scaleQ8, delta);
                }
            }
            GroupMemoryBarrierWithGroupSync();
            if (tid < 49u) {
                int ox = int(tid % 7u) - 3;
                int oy = int(tid / 7u) - 3;
                int dx = lhx + ox;
                int dy = lhy + oy;
                if (dx >= -20 && dx <= 20 && dy >= -20 && dy <= 20 &&
                    !(dx >= -4 && dx <= 4 && dy >= -4 && dy <= 4)) {
                    uint rOffX = uint(3 - ox);
                    uint rOffY = uint(3 - oy);
                    uint sad = 0u;
                    [unroll] for (uint py = 0u; py < 8u; ++py) {
                        uint cRow = py * 8u;
                        uint rRow = (rOffY + py) * 14u + rOffX;
                        [unroll] for (uint px = 0u; px < 8u; ++px) {
                            sad += uint(abs(int(sCur[cRow + px]) - int(sRef0[rRow + px])));
                        }
                    }
                    uint cost = sad + 2u * uint(abs(dx) + abs(dy));
                    uint key = (cost << 8u) | (117u + tid);
                    if (key < bestKey) bestKey = key;
                }
            }
        }
    }

    sBest[tid] = bestKey;
    GroupMemoryBarrierWithGroupSync();
    if (tid < 32u) sBest[tid] = min(sBest[tid], sBest[tid + 32u]);
    GroupMemoryBarrierWithGroupSync();
    if (tid < 16u) sBest[tid] = min(sBest[tid], sBest[tid + 16u]);
    GroupMemoryBarrierWithGroupSync();
    if (tid < 8u)  sBest[tid] = min(sBest[tid], sBest[tid + 8u]);
    GroupMemoryBarrierWithGroupSync();
    if (tid < 4u)  sBest[tid] = min(sBest[tid], sBest[tid + 4u]);
    GroupMemoryBarrierWithGroupSync();

    if (tid == 0u) {
        uint bk = min(min(sBest[0], sBest[1]), min(sBest[2], sBest[3]));
        uint idx = bk & 0xFFu;
        int bestDx = 0;
        int bestDy = 0;
        if (idx < 81u) {
            bestDx = int(idx % 9u) - 4;
            bestDy = int(idx / 9u) - 4;
        } else if (idx < 117u) {
            uint t = idx - 81u;
            uint n = t / 9u;
            uint j = t - n * 9u;
            uint qp = sQ[n];
            int cx = signExt8(qp) * 2;
            int cy = signExt8(qp >> 8u) * 2;
            bestDx = cx + int(j % 3u) - 1;
            bestDy = cy + int(j / 3u) - 1;
        } else {
            uint j = idx - 117u;
            uint lp = sLast;
            int ldx = signExt8(lp);
            int ldy = signExt8(lp >> 8u);
            int lhx = (ldx >= 0) ? ((ldx + 1) / 2) : ((ldx - 1) / 2);
            int lhy = (ldy >= 0) ? ((ldy + 1) / 2) : ((ldy - 1) / 2);
            bestDx = lhx + int(j % 7u) - 3;
            bestDy = lhy + int(j / 7u) - 3;
        }
        uint ux = uint(bestDx) & 0xFFu;
        uint uy = uint(bestDy) & 0xFFu;
        hOut.Store((ty * c1 + tx) * 4u, ux | (uy << 8u));
    }
}
#endif

#ifdef STEP_MATCH_F
Texture2D<float> curTex : register(t0);
Texture2D<float> prevTex : register(t1);
SamplerState sPoint : register(s0);
ByteAddressBuffer metaRO : register(t2);
ByteAddressBuffer hIn : register(t3);
ByteAddressBuffer lastIn : register(t4);
RWByteAddressBuffer outTiles : register(u0);

// 2D 4x4 tile block per 64-thread workgroup (32x32 px isotropic L1 locality),
// 4 threads/tile (lane = quad-row 0..3 -> 16 VGPRs for cur), double-buffered sTileSad
// (1 barrier per candidate vs 6 in legacy 64t/tile), plus workgroup sMaxN0 & sAnyActive early exit.
groupshared float sTileSad[2][64];
groupshared uint sMaxN0;
groupshared uint sAnyActive;

int signExt8(uint v) {
    int s = int(v & 0xFFu);
    return (s >= 128) ? (s - 256) : s;
}

float4 fetchPrev4(float2 uv, bool useAdj, uint ratioMode, uint scaleQ8, int delta) {
    float4 r4 = prevTex.GatherRed(sPoint, uv) * 255.0;
    if (useAdj) {
        uint4 pv = uint4(r4 + 0.5);
        uint4 av = (ratioMode != 0u) ? min(255u, (pv * scaleQ8 + 128u) >> 8u)
                                     : uint4(clamp(int4(pv) + delta, 0, 255));
        r4 = float4(av);
    }
    return r4;
}

[numthreads(4, 4, 4)]
void csStepMatchF(uint3 groupId : SV_GroupID, uint3 gtid : SV_GroupThreadID, uint gi : SV_GroupIndex) {
    uint lane = gtid.x;                  // 0..3 -> quad-row (2 pixel rows)
    uint sub = gtid.z * 4u + gtid.y;     // 0..15 -> 4x4 tile block
    uint tx = groupId.x * 4u + gtid.y;
    uint ty = groupId.y * 4u + gtid.z;
    uint c0 = uint(p0), r0 = uint(p1), c1 = uint(p2), r1 = uint(p3), pad0 = uint(p4);
    uint hasLastStep = p5;
    float2 invSz = float2(1.0 / float(p6), 1.0 / float(p7));
    bool valid = (tx < c0 && ty < r0);
    int2 tcoord = int2(int(tx * 8u + pad0), int(ty * 8u + pad0));
    bool useAdj = (metaRO.Load(32u) != 0u);
    uint ratioMode = useAdj ? metaRO.Load(36u) : 0u;
    uint scaleQ8 = useAdj ? metaRO.Load(40u) : 256u;
    int delta = useAdj ? asint(metaRO.Load(44u)) : 0;
    uint sBase = sub * 4u;

    if (gi == 0u) { sMaxN0 = 1u; sAnyActive = 0u; }

    float4 c0q = 0, c1q = 0, c2q = 0, c3q = 0;
    float mySad0 = 0.0;
    if (valid) {
        float pyf = float(tcoord.y + int(lane * 2u)) + 1.0;
        float2 u0 = float2(float(tcoord.x + 0) + 1.0, pyf) * invSz;
        float2 u1 = float2(float(tcoord.x + 2) + 1.0, pyf) * invSz;
        float2 u2 = float2(float(tcoord.x + 4) + 1.0, pyf) * invSz;
        float2 u3 = float2(float(tcoord.x + 6) + 1.0, pyf) * invSz;
        c0q = curTex.GatherRed(sPoint, u0) * 255.0;
        c1q = curTex.GatherRed(sPoint, u1) * 255.0;
        c2q = curTex.GatherRed(sPoint, u2) * 255.0;
        c3q = curTex.GatherRed(sPoint, u3) * 255.0;
        float4 r0q = fetchPrev4(u0, useAdj, ratioMode, scaleQ8, delta);
        float4 r1q = fetchPrev4(u1, useAdj, ratioMode, scaleQ8, delta);
        float4 r2q = fetchPrev4(u2, useAdj, ratioMode, scaleQ8, delta);
        float4 r3q = fetchPrev4(u3, useAdj, ratioMode, scaleQ8, delta);
        mySad0 = dot(abs(c0q - r0q), 1.0) + dot(abs(c1q - r1q), 1.0)
               + dot(abs(c2q - r2q), 1.0) + dot(abs(c3q - r3q), 1.0);
    }
    sTileSad[0][sBase + lane] = mySad0;
    GroupMemoryBarrierWithGroupSync();

    uint bestCost = uint(sTileSad[0][sBase] + sTileSad[0][sBase + 1u] + sTileSad[0][sBase + 2u] + sTileSad[0][sBase + 3u] + 0.5);
    int2 bestD = int2(0, 0);

    int2 cands[16];
    uint n = 1u;
    cands[0] = int2(0, 0);
    // Bit-exact early-out: for any (dx,dy) != (0,0), cost = sad + |dx|+|dy| >= 1,
    // so when bestCost <= 1 no non-zero candidate can strictly satisfy cost < bestCost.
    if (valid && bestCost > 1u) {
        if (hasLastStep != 0u) {
            uint lp = lastIn.Load((ty * c0 + tx) * 4u);
            if (((lp >> 16u) & 1u) != 0u) {
                int dx = clamp(signExt8(lp), -40, 40);
                int dy = clamp(signExt8(lp >> 8u), -40, 40);
                if (dx != 0 || dy != 0) cands[n++] = int2(dx, dy);
            }
        }
        int hx0 = clamp((int(tx) - 1) >> 1, 0, int(c1) - 1);
        int hx1 = clamp((int(tx) + 1) >> 1, 0, int(c1) - 1);
        int hy0 = clamp((int(ty) - 1) >> 1, 0, int(r1) - 1);
        int hy1 = clamp((int(ty) + 1) >> 1, 0, int(r1) - 1);
        uint hidx[4] = {
            uint(hy0) * c1 + uint(hx0), uint(hy0) * c1 + uint(hx1),
            uint(hy1) * c1 + uint(hx0), uint(hy1) * c1 + uint(hx1)
        };
        [unroll] for (uint hi = 0u; hi < 4u; ++hi) {
            uint hp = hIn.Load(hidx[hi] * 4u);
            int dx = clamp(signExt8(hp) * 2, -40, 40);
            int dy = clamp(signExt8(hp >> 8u) * 2, -40, 40);
            bool seen = false;
            for (uint k = 0u; k < n; ++k) {
                if (cands[k].x == dx && cands[k].y == dy) { seen = true; break; }
            }
            if (!seen) cands[n++] = int2(dx, dy);
        }
        if (lane == 0u) {
            uint d0;
            InterlockedMax(sMaxN0, n, d0);
            sAnyActive = 1u;
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (sAnyActive != 0u) {
        uint n0 = n;
        uint maxN0 = sMaxN0;
        uint buf = 1u;
        for (uint k = 1u; k < maxN0; ++k) {
            float ms = 0.0;
            if (valid && bestCost > 1u && k < n0) {
                int2 base = tcoord - cands[k];
                float pyf = float(base.y + int(lane * 2u)) + 1.0;
                float2 u0 = float2(float(base.x + 0) + 1.0, pyf) * invSz;
                float2 u1 = float2(float(base.x + 2) + 1.0, pyf) * invSz;
                float2 u2 = float2(float(base.x + 4) + 1.0, pyf) * invSz;
                float2 u3 = float2(float(base.x + 6) + 1.0, pyf) * invSz;
                float4 r0q = fetchPrev4(u0, useAdj, ratioMode, scaleQ8, delta);
                float4 r1q = fetchPrev4(u1, useAdj, ratioMode, scaleQ8, delta);
                float4 r2q = fetchPrev4(u2, useAdj, ratioMode, scaleQ8, delta);
                float4 r3q = fetchPrev4(u3, useAdj, ratioMode, scaleQ8, delta);
                ms = dot(abs(c0q - r0q), 1.0) + dot(abs(c1q - r1q), 1.0)
                   + dot(abs(c2q - r2q), 1.0) + dot(abs(c3q - r3q), 1.0);
            }
            sTileSad[buf][sBase + lane] = ms;
            GroupMemoryBarrierWithGroupSync();
            if (valid && bestCost > 1u && k < n0) {
                uint cost = uint(sTileSad[buf][sBase] + sTileSad[buf][sBase + 1u] + sTileSad[buf][sBase + 2u] + sTileSad[buf][sBase + 3u] + 0.5)
                          + uint(abs(cands[k].x) + abs(cands[k].y));
                if (cost < bestCost) { bestCost = cost; bestD = cands[k]; }
            }
            buf ^= 1u;
        }

        int bx = bestD.x;
        int by = bestD.y;
        for (uint j = 0u; j < 9u; ++j) {
            if (j == 4u) continue;
            bool active = false;
            int dx = 0, dy = 0;
            float ms = 0.0;
            if (valid && bestCost > 1u) {
                dx = clamp(bx + int(j % 3u) - 1, -40, 40);
                dy = clamp(by + int(j / 3u) - 1, -40, 40);
                bool seen = false;
                for (uint k = 0u; k < n; ++k) {
                    if (cands[k].x == dx && cands[k].y == dy) { seen = true; break; }
                }
                if (!seen) {
                    if (n < 16u) cands[n++] = int2(dx, dy);
                    if (uint(abs(dx) + abs(dy)) < bestCost) {
                        active = true;
                        int2 base = tcoord - int2(dx, dy);
                        float pyf = float(base.y + int(lane * 2u)) + 1.0;
                        float2 u0 = float2(float(base.x + 0) + 1.0, pyf) * invSz;
                        float2 u1 = float2(float(base.x + 2) + 1.0, pyf) * invSz;
                        float2 u2 = float2(float(base.x + 4) + 1.0, pyf) * invSz;
                        float2 u3 = float2(float(base.x + 6) + 1.0, pyf) * invSz;
                        float4 r0q = fetchPrev4(u0, useAdj, ratioMode, scaleQ8, delta);
                        float4 r1q = fetchPrev4(u1, useAdj, ratioMode, scaleQ8, delta);
                        float4 r2q = fetchPrev4(u2, useAdj, ratioMode, scaleQ8, delta);
                        float4 r3q = fetchPrev4(u3, useAdj, ratioMode, scaleQ8, delta);
                        ms = dot(abs(c0q - r0q), 1.0) + dot(abs(c1q - r1q), 1.0)
                           + dot(abs(c2q - r2q), 1.0) + dot(abs(c3q - r3q), 1.0);
                    }
                }
            }
            sTileSad[buf][sBase + lane] = ms;
            GroupMemoryBarrierWithGroupSync();
            if (active) {
                uint cost = uint(sTileSad[buf][sBase] + sTileSad[buf][sBase + 1u] + sTileSad[buf][sBase + 2u] + sTileSad[buf][sBase + 3u] + 0.5)
                          + uint(abs(dx) + abs(dy));
                if (cost < bestCost) { bestCost = cost; bestD = int2(dx, dy); }
            }
            buf ^= 1u;
        }
    }

    if (valid && lane == 0u) {
        uint ux = uint(clamp(bestD.x, -127, 127)) & 0xFFu;
        uint uy = uint(clamp(bestD.y, -127, 127)) & 0xFFu;
        uint ua = (bestCost < 1024u) ? 1u : 0u;
        uint uc = min(bestCost, 32767u);
        outTiles.Store((ty * c0 + tx) * 4u, ux | (uy << 8u) | (ua << 16u) | (uc << 17u));
    }
}
#endif
)hlsl";

class Engine {
public:
    static constexpr uint32_t kRing = 4u;
    static constexpr uint32_t kOutRing = 8u; // >= max in-flight Direct draws (3) + 4 recent reads
    static constexpr uint32_t kPad0 = 40u;
    static constexpr uint32_t kPad1 = 24u;
    static constexpr uint32_t kPad2 = 16u;

    struct RecordInfo {
        uint32_t step_slot = 0;
        bool produced_step = false;
        uint32_t tile_count = 0;
        ID3D12Resource* out_tiles_buf = nullptr;
    };

    Engine() = default;
    ~Engine() = default;
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    void init(ID3D12Device* device, uint32_t width, uint32_t height) {
        if (!device || width < 64u || height < 64u) {
            throw std::runtime_error("[dx12-flow-steps] Invalid init arguments");
        }
        dev_ = device;
        w_[0] = width;
        h_[0] = height;
        w_[1] = std::max(8u, (w_[0] + 1u) / 2u);
        h_[1] = std::max(8u, (h_[0] + 1u) / 2u);
        w_[2] = std::max(8u, (w_[1] + 1u) / 2u);
        h_[2] = std::max(8u, (h_[1] + 1u) / 2u);
        c_[0] = (w_[0] + 7u) / 8u; r_[0] = (h_[0] + 7u) / 8u;
        c_[1] = (w_[1] + 7u) / 8u; r_[1] = (h_[1] + 7u) / 8u;
        c_[2] = (w_[2] + 7u) / 8u; r_[2] = (h_[2] + 7u) / 8u;

        build_pipelines();
        build_resources();
        reset_history();
        ready_ = true;
    }

    bool ready() const { return ready_; }
    uint32_t width() const { return w_[0]; }
    uint32_t height() const { return h_[0]; }
    uint32_t cols() const { return c_[0]; }
    uint32_t rows() const { return r_[0]; }
    uint32_t tile_count() const { return c_[0] * r_[0]; }

    void reset_history() {
        has_prev_ = false;
        has_last_step_ = false;
        needs_zero_ = true;
        cur_slot_ = 0;
        out_cur_slot_ = 0;
        prev_slot_ = 0;
        last_step_slot_ = 0;
        recent_count_ = 0;
        recent_slots_[0] = 0;
        recent_slots_[1] = 0;
        recent_slots_[2] = 0;
        recent_slots_[3] = 0;
    }

    ID3D12Resource* tile_buffer(uint32_t step_slot) const {
        return out_tiles_[step_slot % kOutRing].Get();
    }
    int recent_step_count() const { return recent_count_; }
    uint32_t recent_step_slot(int idx) const {
        if (idx >= 0 && idx < recent_count_) return recent_slots_[idx];
        return recent_slots_[0];
    }

    // Bind up to 3 persistent source compact textures (caller's 3-slot ring) once after init.
    void register_compact_srvs(ID3D12Resource* const* compact_texs, uint32_t count,
                               DXGI_FORMAT fmt = DXGI_FORMAT_R16G16B16A16_FLOAT) {
        const uint32_t n = std::min(count, 3u);
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = fmt;
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Texture2D.MipLevels = 1;
        for (uint32_t i = 0; i < n; ++i) {
            if (compact_texs[i]) {
                dev_->CreateShaderResourceView(compact_texs[i], &d, cpu_desc(kDescSrcCompactBase + i));
            }
        }
    }

    // Record inside caller's existing Compute (cross_queue_out=true) or Direct (cross_queue_out=false)
    // command list (0 extra submits, 0 fences). Caller must ensure `srcCompact[compact_slot]` is in
    // NON_PIXEL_SHADER_RESOURCE (or COMMON). When cross_queue_out=true, out_tiles_[out_slot] decays
    // to COMMON so Direct's csFlowCatchup can implicitly promote & read it across queues cleanly.
    RecordInfo record(ID3D12GraphicsCommandList* cmd, uint32_t compact_slot, uint32_t y_offset,
                      bool cross_queue_out = false) {
        if (!ready_ || !cmd) return {};
        const uint32_t slot = cur_slot_;
        const uint32_t out_slot = out_cur_slot_;
        const bool do_match = has_prev_;
        const uint32_t pslot = prev_slot_;

        ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
        cmd->SetDescriptorHeaps(1, heaps);

        // 0. One-time clear of all 4 lumaSum slots after init/reset (steady-state frames self-zero in csStepPyr!)
        if (needs_zero_) {
            needs_zero_ = false;
            cmd->SetComputeRootSignature(rs_zero_.Get());
            cmd->SetPipelineState(pso_zero_.Get());
            StepPC pc{};
            cmd->SetComputeRoot32BitConstants(0, 8, &pc, 0);
            cmd->SetComputeRootUnorderedAccessView(1, meta_buf_->GetGPUVirtualAddress());
            cmd->Dispatch(1, 1, 1);
            auto b = uav_bar(meta_buf_.Get());
            cmd->ResourceBarrier(1, &b);
        }

        // 1. RGB -> padded R8_UNORM L0 + atomic lumaSum
        {
            if (ring_[slot].st[0] != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                auto b = tr_bar(ring_[slot].l[0].Get(), ring_[slot].st[0], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                ring_[slot].st[0] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                cmd->ResourceBarrier(1, &b);
            }
            cmd->SetComputeRootSignature(rs_luma_.Get());
            cmd->SetPipelineState(pso_luma_.Get());
            StepPC pc{int32_t(w_[0]), int32_t(h_[0]), int32_t(kPad0), int32_t(y_offset), 0, slot, 0, 0};
            cmd->SetComputeRoot32BitConstants(0, 8, &pc, 0);
            cmd->SetComputeRootDescriptorTable(1, gpu_desc(kDescSrcCompactBase + (compact_slot % 3u)));
            cmd->SetComputeRootDescriptorTable(2, gpu_desc(desc_ring_uav(slot, 0)));
            cmd->SetComputeRootUnorderedAccessView(3, meta_buf_->GetGPUVirtualAddress());
            cmd->Dispatch((w_[0] + 2u * kPad0 + 7u) / 8u, (h_[0] + 2u * kPad0 + 7u) / 8u, 1u);
        }

        // 2a. L0 -> L1 + meanLuma + self-zero curSlot sum
        {
            D3D12_RESOURCE_BARRIER bars[3]{};
            UINT nb = 0;
            bars[nb++] = tr_bar(ring_[slot].l[0].Get(), ring_[slot].st[0], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            ring_[slot].st[0] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            if (ring_[slot].st[1] != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                bars[nb++] = tr_bar(ring_[slot].l[1].Get(), ring_[slot].st[1], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                ring_[slot].st[1] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
            bars[nb++] = uav_bar(meta_buf_.Get());
            cmd->ResourceBarrier(nb, bars);

            cmd->SetComputeRootSignature(rs_pyr_.Get());
            cmd->SetPipelineState(pso_pyr_.Get());
            StepPC pc{int32_t(w_[0]), int32_t(h_[0]), int32_t(kPad0),
                      int32_t(w_[1]), int32_t(h_[1]), kPad1,
                      slot | (pslot << 8u), 1u | (do_match ? 2u : 0u)};
            cmd->SetComputeRoot32BitConstants(0, 8, &pc, 0);
            cmd->SetComputeRootDescriptorTable(1, gpu_desc(desc_ring_srv(slot, 0)));
            cmd->SetComputeRootDescriptorTable(2, gpu_desc(desc_ring_uav(slot, 1)));
            cmd->SetComputeRootUnorderedAccessView(3, meta_buf_->GetGPUVirtualAddress());
            cmd->Dispatch((w_[1] + 2u * kPad1 + 7u) / 8u, (h_[1] + 2u * kPad1 + 7u) / 8u, 1u);
        }

        // 2b. L1 -> L2 + transition meta -> NON_PIXEL_SRV in parallel
        {
            D3D12_RESOURCE_BARRIER bars[3]{};
            UINT nb = 0;
            bars[nb++] = tr_bar(ring_[slot].l[1].Get(), ring_[slot].st[1], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            ring_[slot].st[1] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            if (ring_[slot].st[2] != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                bars[nb++] = tr_bar(ring_[slot].l[2].Get(), ring_[slot].st[2], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                ring_[slot].st[2] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
            if (do_match) {
                bars[nb++] = tr_bar(meta_buf_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            cmd->ResourceBarrier(nb, bars);

            cmd->SetComputeRootSignature(rs_pyr_ro_.Get());
            cmd->SetPipelineState(pso_pyr_ro_.Get());
            StepPC pc{int32_t(w_[1]), int32_t(h_[1]), int32_t(kPad1),
                      int32_t(w_[2]), int32_t(h_[2]), kPad2, 0u, 0u};
            cmd->SetComputeRoot32BitConstants(0, 8, &pc, 0);
            cmd->SetComputeRootDescriptorTable(1, gpu_desc(desc_ring_srv(slot, 1)));
            cmd->SetComputeRootDescriptorTable(2, gpu_desc(desc_ring_uav(slot, 2)));
            cmd->Dispatch((w_[2] + 2u * kPad2 + 7u) / 8u, (h_[2] + 2u * kPad2 + 7u) / 8u, 1u);

            D3D12_RESOURCE_BARRIER b2[2]{};
            UINT nb2 = 0;
            b2[nb2++] = tr_bar(ring_[slot].l[2].Get(), ring_[slot].st[2],
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            ring_[slot].st[2] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            if (do_match && q_state_ != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                b2[nb2++] = tr_bar(q_buf_.Get(), q_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                q_state_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
            cmd->ResourceBarrier(nb2, b2);
        }

        if (do_match) {
            // 3. Quarter L2 match (zero ExecuteIndirect; inline bright-adjust from prevL0 if |meanDiff|>2)
            {
                cmd->SetComputeRootSignature(rs_match_q_.Get());
                cmd->SetPipelineState(pso_match_q_.Get());
                StepPC pc{int32_t(c_[2]), int32_t(r_[2]), int32_t(kPad2),
                          int32_t(w_[2] | (h_[2] << 16u)), int32_t(w_[1] | (h_[1] << 16u)),
                          kPad0 | (w_[0] << 16u), h_[0], 0u};
                cmd->SetComputeRoot32BitConstants(0, 8, &pc, 0);
                cmd->SetComputeRootDescriptorTable(1, gpu_desc(desc_ring_srv(slot, 2)));
                cmd->SetComputeRootDescriptorTable(2, gpu_desc(desc_ring_srv(pslot, 2)));
                cmd->SetComputeRootDescriptorTable(3, gpu_desc(desc_ring_srv(pslot, 0)));
                cmd->SetComputeRootShaderResourceView(4, meta_buf_->GetGPUVirtualAddress());
                cmd->SetComputeRootUnorderedAccessView(5, q_buf_->GetGPUVirtualAddress());
                cmd->Dispatch(c_[2], r_[2], 1u);
            }

            // 4. Half L1 match
            {
                D3D12_RESOURCE_BARRIER bars[2]{};
                UINT nb = 0;
                bars[nb++] = tr_bar(q_buf_.Get(), q_state_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                q_state_ = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                if (h_state_ != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                    bars[nb++] = tr_bar(h_buf_.Get(), h_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    h_state_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                }
                cmd->ResourceBarrier(nb, bars);

                cmd->SetComputeRootSignature(rs_match_h_.Get());
                cmd->SetPipelineState(pso_match_h_.Get());
                StepPC pc{int32_t(c_[1] | (r_[1] << 16u)), int32_t(c_[2] | (r_[2] << 16u)),
                          int32_t(c_[0] | (r_[0] << 16u)), int32_t(w_[1] | (h_[1] << 16u)),
                          int32_t(w_[0] | (h_[0] << 16u)), kPad1 | (kPad0 << 16u),
                          has_last_step_ ? 1u : 0u, 0u};
                cmd->SetComputeRoot32BitConstants(0, 8, &pc, 0);
                cmd->SetComputeRootDescriptorTable(1, gpu_desc(desc_ring_srv(slot, 1)));
                cmd->SetComputeRootDescriptorTable(2, gpu_desc(desc_ring_srv(pslot, 1)));
                cmd->SetComputeRootDescriptorTable(3, gpu_desc(desc_ring_srv(pslot, 0)));
                cmd->SetComputeRootShaderResourceView(4, meta_buf_->GetGPUVirtualAddress());
                cmd->SetComputeRootShaderResourceView(5, q_buf_->GetGPUVirtualAddress());
                cmd->SetComputeRootShaderResourceView(6, out_tiles_[last_step_slot_]->GetGPUVirtualAddress());
                cmd->SetComputeRootUnorderedAccessView(7, h_buf_->GetGPUVirtualAddress());
                cmd->Dispatch(c_[1], r_[1], 1u);
            }

            // 5. Full L0 match (4x4 tile blocks, 4 threads/tile, 1 barrier/cand) -> out_tiles_[out_slot]
            {
                D3D12_RESOURCE_BARRIER bars[2]{};
                UINT nb = 0;
                bars[nb++] = tr_bar(h_buf_.Get(), h_state_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                h_state_ = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                if (out_state_[out_slot] != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                    bars[nb++] = tr_bar(out_tiles_[out_slot].Get(), out_state_[out_slot], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    out_state_[out_slot] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                }
                cmd->ResourceBarrier(nb, bars);

                cmd->SetComputeRootSignature(rs_match_f_.Get());
                cmd->SetPipelineState(pso_match_f_.Get());
                StepPC pc{int32_t(c_[0]), int32_t(r_[0]), int32_t(c_[1]), int32_t(r_[1]),
                          int32_t(kPad0), has_last_step_ ? 1u : 0u, w_[0] + 2u * kPad0, h_[0] + 2u * kPad0};
                cmd->SetComputeRoot32BitConstants(0, 8, &pc, 0);
                cmd->SetComputeRootDescriptorTable(1, gpu_desc(desc_ring_srv(slot, 0)));
                cmd->SetComputeRootDescriptorTable(2, gpu_desc(desc_ring_srv(pslot, 0)));
                cmd->SetComputeRootShaderResourceView(3, meta_buf_->GetGPUVirtualAddress());
                cmd->SetComputeRootShaderResourceView(4, h_buf_->GetGPUVirtualAddress());
                cmd->SetComputeRootShaderResourceView(5, out_tiles_[last_step_slot_]->GetGPUVirtualAddress());
                cmd->SetComputeRootUnorderedAccessView(6, out_tiles_[out_slot]->GetGPUVirtualAddress());
                cmd->Dispatch((c_[0] + 3u) / 4u, (r_[0] + 3u) / 4u, 1u);

                // Transition out_tiles_[out_slot] -> COMMON (cross-queue Compute->Direct) or NON_PIXEL_SRV (same queue)
                // and meta_buf_ -> UNORDERED_ACCESS (ready for next frame!)
                const D3D12_RESOURCE_STATES out_dst = cross_queue_out
                    ? D3D12_RESOURCE_STATE_COMMON
                    : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                D3D12_RESOURCE_BARRIER fin[2]{
                    tr_bar(out_tiles_[out_slot].Get(), out_state_[out_slot], out_dst),
                    tr_bar(meta_buf_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                };
                out_state_[out_slot] = out_dst;
                cmd->ResourceBarrier(2, fin);
            }
        }

        RecordInfo info{};
        info.step_slot = out_slot;
        info.produced_step = do_match;
        info.tile_count = c_[0] * r_[0];
        info.out_tiles_buf = out_tiles_[out_slot].Get();

        if (do_match) {
            last_step_slot_ = out_slot;
            has_last_step_ = true;
            recent_slots_[3] = recent_slots_[2];
            recent_slots_[2] = recent_slots_[1];
            recent_slots_[1] = recent_slots_[0];
            recent_slots_[0] = out_slot;
            recent_count_ = std::min(4, recent_count_ + 1);
            out_cur_slot_ = (out_slot + 1u) % kOutRing;
        }
        prev_slot_ = slot;
        has_prev_ = true;
        cur_slot_ = (slot + 1u) % kRing;
        return info;
    }

    // Optional test/diagnostic helper: copy out_tiles_[step_slot] to a caller readback buffer.
    void record_readback_copy(ID3D12GraphicsCommandList* cmd, uint32_t step_slot, ID3D12Resource* dst_readback) {
        const uint32_t s = step_slot % kOutRing;
        auto prevSt = out_state_[s];
        auto b0 = tr_bar(out_tiles_[s].Get(), prevSt, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmd->ResourceBarrier(1, &b0);
        cmd->CopyBufferRegion(dst_readback, 0, out_tiles_[s].Get(), 0, UINT64(c_[0]) * UINT64(r_[0]) * 4u);
        auto b1 = tr_bar(out_tiles_[s].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, prevSt);
        cmd->ResourceBarrier(1, &b1);
    }

private:
    struct StepPC {
        int32_t p0, p1, p2, p3, p4;
        uint32_t p5, p6, p7;
    };
    static_assert(sizeof(StepPC) == 32);

    struct PyrSlot {
        ComPtr<ID3D12Resource> l[3];
        D3D12_RESOURCE_STATES st[3] = {
            D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_COMMON,
        };
    };

    static constexpr uint32_t kDescRingSrvBase = 0u;     // 4 * 3 = 12
    static constexpr uint32_t kDescRingUavBase = 12u;    // 4 * 3 = 12
    static constexpr uint32_t kDescSrcCompactBase = 24u; // 3
    static constexpr uint32_t kDescTotal = 28u;

    static uint32_t desc_ring_srv(uint32_t slot, uint32_t lev) { return kDescRingSrvBase + (slot % kRing) * 3u + lev; }
    static uint32_t desc_ring_uav(uint32_t slot, uint32_t lev) { return kDescRingUavBase + (slot % kRing) * 3u + lev; }

    static void check(HRESULT hr, const char* msg) {
        if (FAILED(hr)) {
            char buf[128];
            std::snprintf(buf, sizeof(buf), "[dx12-flow-steps] %s failed (0x%08lX)", msg, (unsigned long)hr);
            throw std::runtime_error(buf);
        }
    }

    static D3D12_RESOURCE_BARRIER tr_bar(ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
        return b;
    }

    static D3D12_RESOURCE_BARRIER uav_bar(ID3D12Resource* r) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        b.UAV.pResource = r;
        return b;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE cpu_desc(uint32_t idx) const {
        auto h = heap_->GetCPUDescriptorHandleForHeapStart();
        h.ptr += SIZE_T(idx) * SIZE_T(desc_stride_);
        return h;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE gpu_desc(uint32_t idx) const {
        auto h = heap_->GetGPUDescriptorHandleForHeapStart();
        h.ptr += UINT64(idx) * UINT64(desc_stride_);
        return h;
    }

    static ComPtr<ID3DBlob> compile_cs(const char* entry, const char* macro_name) {
        static std::mutex mu;
        static std::unordered_map<std::string, ComPtr<ID3DBlob>> cache;
        const std::string key = std::string(entry) + "|" + macro_name;
        {
            std::lock_guard<std::mutex> lk(mu);
            auto it = cache.find(key);
            if (it != cache.end() && it->second) return it->second;
        }
        static HMODULE dll = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) throw std::runtime_error("[dx12-flow-steps] Missing d3dcompiler_47.dll");
        auto fn = reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(dll, "D3DCompile"));
        if (!fn) throw std::runtime_error("[dx12-flow-steps] Missing D3DCompile");
        D3D_SHADER_MACRO defs[2] = {{macro_name, "1"}, {nullptr, nullptr}};
        ComPtr<ID3DBlob> code, err;
        HRESULT hr = fn(kStepShaders, sizeof(kStepShaders) - 1, nullptr, defs, nullptr,
                        entry, "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
        if (FAILED(hr)) {
            throw std::runtime_error(err ? std::string("[dx12-flow-steps] ") + static_cast<const char*>(err->GetBufferPointer())
                                         : "[dx12-flow-steps] D3DCompile failed");
        }
        {
            std::lock_guard<std::mutex> lk(mu);
            cache[key] = code;
        }
        return code;
    }

    ComPtr<ID3D12RootSignature> make_rs(const D3D12_ROOT_PARAMETER* params, UINT count, bool with_sampler = false) {
        D3D12_STATIC_SAMPLER_DESC samp{};
        samp.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        samp.AddressU = samp.AddressV = samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        samp.MaxLOD = D3D12_FLOAT32_MAX;
        samp.ShaderRegister = 0;
        samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC d{};
        d.NumParameters = count;
        d.pParameters = params;
        d.NumStaticSamplers = with_sampler ? 1u : 0u;
        d.pStaticSamplers = with_sampler ? &samp : nullptr;
        d.Flags = D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS |
                  D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
                  D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
                  D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS |
                  D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS;
        ComPtr<ID3DBlob> blob, err;
        check(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err), "SerializeRootSignature");
        ComPtr<ID3D12RootSignature> rs;
        check(dev_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rs)), "CreateRootSignature");
        return rs;
    }

    ComPtr<ID3D12PipelineState> make_pso(ID3D12RootSignature* rs, ID3DBlob* cs) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = rs;
        d.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        ComPtr<ID3D12PipelineState> pso;
        check(dev_->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso)), "CreateComputePipelineState");
        return pso;
    }

    void build_pipelines() {
        auto make_consts = []() {
            D3D12_ROOT_PARAMETER p{};
            p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            p.Constants = {0, 0, 8};
            return p;
        };
        auto make_srv_tbl = [](D3D12_DESCRIPTOR_RANGE& r, UINT reg) {
            r = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, reg, 0, 0};
            D3D12_ROOT_PARAMETER p{};
            p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            p.DescriptorTable = {1, &r};
            return p;
        };
        auto make_uav_tbl = [](D3D12_DESCRIPTOR_RANGE& r, UINT reg) {
            r = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, reg, 0, 0};
            D3D12_ROOT_PARAMETER p{};
            p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            p.DescriptorTable = {1, &r};
            return p;
        };
        auto make_root_srv = [](UINT reg) {
            D3D12_ROOT_PARAMETER p{};
            p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            p.Descriptor = {reg, 0};
            return p;
        };
        auto make_root_uav = [](UINT reg) {
            D3D12_ROOT_PARAMETER p{};
            p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            p.Descriptor = {reg, 0};
            return p;
        };

        // ZeroAll: b0, u0(root)
        {
            D3D12_ROOT_PARAMETER ps[2] = {make_consts(), make_root_uav(0)};
            rs_zero_ = make_rs(ps, 2);
            pso_zero_ = make_pso(rs_zero_.Get(), compile_cs("csStepZeroAll", "STEP_ZERO_ALL").Get());
        }
        // Luma & Pyr: b0, t0(tbl), u0(tbl), u1(root)
        {
            D3D12_DESCRIPTOR_RANGE r0, r1;
            D3D12_ROOT_PARAMETER ps[4] = {make_consts(), make_srv_tbl(r0, 0), make_uav_tbl(r1, 0), make_root_uav(1)};
            rs_luma_ = make_rs(ps, 4);
            rs_pyr_ = make_rs(ps, 4, true);
            pso_luma_ = make_pso(rs_luma_.Get(), compile_cs("csStepLuma", "STEP_LUMA").Get());
            pso_pyr_ = make_pso(rs_pyr_.Get(), compile_cs("csStepPyr", "STEP_PYR").Get());
        }
        // PyrRO: b0, t0(tbl), u0(tbl) + s0
        {
            D3D12_DESCRIPTOR_RANGE r0, r1;
            D3D12_ROOT_PARAMETER ps[3] = {make_consts(), make_srv_tbl(r0, 0), make_uav_tbl(r1, 0)};
            rs_pyr_ro_ = make_rs(ps, 3, true);
            pso_pyr_ro_ = make_pso(rs_pyr_ro_.Get(), compile_cs("csStepPyrRo", "STEP_PYR_RO").Get());
        }
        // MatchQ: b0, t0(tbl), t1(tbl), t2(tbl), t3(root), u0(root) + s0
        {
            D3D12_DESCRIPTOR_RANGE r0, r1, r2;
            D3D12_ROOT_PARAMETER ps[6] = {
                make_consts(), make_srv_tbl(r0, 0), make_srv_tbl(r1, 1), make_srv_tbl(r2, 2),
                make_root_srv(3), make_root_uav(0),
            };
            rs_match_q_ = make_rs(ps, 6, true);
            pso_match_q_ = make_pso(rs_match_q_.Get(), compile_cs("csStepMatchQ", "STEP_MATCH_Q").Get());
        }
        // MatchH: b0, t0(tbl), t1(tbl), t2(tbl), t3(root), t4(root), t5(root), u0(root) + s0
        {
            D3D12_DESCRIPTOR_RANGE r0, r1, r2;
            D3D12_ROOT_PARAMETER ps[8] = {
                make_consts(), make_srv_tbl(r0, 0), make_srv_tbl(r1, 1), make_srv_tbl(r2, 2),
                make_root_srv(3), make_root_srv(4), make_root_srv(5), make_root_uav(0),
            };
            rs_match_h_ = make_rs(ps, 8, true);
            pso_match_h_ = make_pso(rs_match_h_.Get(), compile_cs("csStepMatchH", "STEP_MATCH_H").Get());
        }
        // MatchF: b0, t0(tbl), t1(tbl), t2(root), t3(root), t4(root), u0(root) + s0
        {
            D3D12_DESCRIPTOR_RANGE r0, r1;
            D3D12_ROOT_PARAMETER ps[7] = {
                make_consts(), make_srv_tbl(r0, 0), make_srv_tbl(r1, 1),
                make_root_srv(2), make_root_srv(3), make_root_srv(4), make_root_uav(0),
            };
            rs_match_f_ = make_rs(ps, 7, true);
            pso_match_f_ = make_pso(rs_match_f_.Get(), compile_cs("csStepMatchF", "STEP_MATCH_F").Get());
        }
    }

    ComPtr<ID3D12Resource> make_r8_tex(uint32_t w, uint32_t h) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = h;
        d.DepthOrArraySize = d.MipLevels = d.SampleDesc.Count = 1;
        d.Format = DXGI_FORMAT_R8_UNORM;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ComPtr<ID3D12Resource> r;
        check(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r)),
              "CreateCommittedResource(R8_UNORM)");
        return r;
    }

    ComPtr<ID3D12Resource> make_uav_buf(UINT64 bytes, D3D12_RESOURCE_STATES init_st) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = std::max<UINT64>(256u, (bytes + 255u) & ~255ull);
        d.Height = d.DepthOrArraySize = d.MipLevels = d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ComPtr<ID3D12Resource> r;
        check(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, init_st, nullptr, IID_PPV_ARGS(&r)),
              "CreateCommittedResource(UAV buf)");
        return r;
    }

    void make_r8_views(ID3D12Resource* tex, uint32_t srv_idx, uint32_t uav_idx) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R8_UNORM;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        dev_->CreateShaderResourceView(tex, &sd, cpu_desc(srv_idx));

        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R8_UNORM;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        dev_->CreateUnorderedAccessView(tex, nullptr, &ud, cpu_desc(uav_idx));
    }

    void build_resources() {
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kDescTotal,
                                      D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        check(dev_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap_)), "CreateDescriptorHeap");
        desc_stride_ = dev_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        const uint32_t pads[3] = {kPad0, kPad1, kPad2};
        for (uint32_t s = 0; s < kRing; ++s) {
            for (uint32_t lev = 0; lev < 3u; ++lev) {
                ring_[s].l[lev] = make_r8_tex(w_[lev] + 2u * pads[lev], h_[lev] + 2u * pads[lev]);
                ring_[s].st[lev] = D3D12_RESOURCE_STATE_COMMON;
                make_r8_views(ring_[s].l[lev].Get(), desc_ring_srv(s, lev), desc_ring_uav(s, lev));
            }
        }

        meta_buf_ = make_uav_buf(256u, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        q_buf_ = make_uav_buf(UINT64(c_[2]) * UINT64(r_[2]) * 4u, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        h_buf_ = make_uav_buf(UINT64(c_[1]) * UINT64(r_[1]) * 4u, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        q_state_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        h_state_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

        const UINT64 tileBytes = UINT64(c_[0]) * UINT64(r_[0]) * 4u;
        for (uint32_t s = 0; s < kOutRing; ++s) {
            out_tiles_[s] = make_uav_buf(tileBytes, D3D12_RESOURCE_STATE_COMMON);
            out_state_[s] = D3D12_RESOURCE_STATE_COMMON;
        }
    }

    ID3D12Device* dev_ = nullptr;
    bool ready_ = false;
    uint32_t w_[3]{}, h_[3]{}, c_[3]{}, r_[3]{};
    uint32_t desc_stride_ = 0;

    ComPtr<ID3D12DescriptorHeap> heap_;
    ComPtr<ID3D12RootSignature> rs_zero_, rs_luma_, rs_pyr_, rs_pyr_ro_, rs_match_q_, rs_match_h_, rs_match_f_;
    ComPtr<ID3D12PipelineState> pso_zero_, pso_luma_, pso_pyr_, pso_pyr_ro_, pso_match_q_, pso_match_h_, pso_match_f_;

    PyrSlot ring_[kRing];
    ComPtr<ID3D12Resource> meta_buf_, q_buf_, h_buf_, out_tiles_[kOutRing];
    D3D12_RESOURCE_STATES q_state_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    D3D12_RESOURCE_STATES h_state_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    D3D12_RESOURCE_STATES out_state_[kOutRing] = {
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON,
    };

    bool has_prev_ = false;
    bool has_last_step_ = false;
    bool needs_zero_ = true;
    uint32_t cur_slot_ = 0;
    uint32_t out_cur_slot_ = 0;
    uint32_t prev_slot_ = 0;
    uint32_t last_step_slot_ = 0;
    int recent_count_ = 0;
    uint32_t recent_slots_[4] = {0, 0, 0, 0};
};

} // namespace dx12_flow_steps
