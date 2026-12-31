#pragma once

// Standalone DX12 HLSL (SM 5.0) inline 3-level SAD short-step motion engine.
// Zero vendor extensions: uses Wave-64 groupshared SAD matching on any D3D12 GPU
// (Adreno X2-90, Adreno X1-85, WARP) with bit-exact parity against
// hexen::flow_steps::CpuShortStepMatcher (native/flow_steps.hpp) and Vulkan vk_flow_steps.hpp.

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
//   48..59 : dispL0 (uint3)
//   64..75 : dispL1 (uint3)
//   80..91 : dispL2 (uint3)

#ifdef STEP_ZERO_SUM
RWByteAddressBuffer metaRW : register(u0);
[numthreads(1, 1, 1)]
void csStepZeroSum(uint3 tid : SV_DispatchThreadID) {
    metaRW.Store((p5 & 3u) * 4u, 0u);
}
#endif

#ifdef STEP_LUMA
Texture2D<float4> srcCompact : register(t0);
RWTexture2D<uint> dstL0 : register(u0);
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
        dstL0[uint2(gx, gy)] = y8;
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
Texture2D<uint> srcTex : register(t0);
RWTexture2D<uint> dstTex : register(u0);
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
        if (isAdj != 0u) {
            int w1 = dstW;
            int h1 = dstH;
            int w2 = max(8, (w1 + 1) / 2);
            int h2 = max(8, (h1 + 1) / 2);
            metaRW.Store3(48u, uint3(uint((srcW + 2 * srcPad + 7) / 8), uint((srcH + 2 * srcPad + 7) / 8), 1u));
            metaRW.Store3(64u, uint3(uint((w1 + 2 * dstPad + 7) / 8), uint((h1 + 2 * dstPad + 7) / 8), 1u));
            metaRW.Store3(80u, uint3(uint((w2 + 32 + 7) / 8), uint((h2 + 32 + 7) / 8), 1u));
        } else {
            metaRW.Store3(48u, uint3(0u, 0u, 0u));
            metaRW.Store3(64u, uint3(0u, 0u, 0u));
            metaRW.Store3(80u, uint3(0u, 0u, 0u));
        }
    }

    int outW = dstW + 2 * dstPad;
    int outH = dstH + 2 * dstPad;
    if (gx >= outW || gy >= outH) return;

    int ox = clamp(gx - dstPad, 0, dstW - 1);
    int oy = clamp(gy - dstPad, 0, dstH - 1);
    int sx0 = ox * 2;
    int sx1 = min(srcW - 1, sx0 + 1);
    int sy0 = oy * 2;
    int sy1 = min(srcH - 1, sy0 + 1);

    uint a = srcTex.Load(int3(sx0 + srcPad, sy0 + srcPad, 0));
    uint b = srcTex.Load(int3(sx1 + srcPad, sy0 + srcPad, 0));
    uint c = srcTex.Load(int3(sx0 + srcPad, sy1 + srcPad, 0));
    uint d = srcTex.Load(int3(sx1 + srcPad, sy1 + srcPad, 0));
    dstTex[uint2(gx, gy)] = (a + b + c + d + 2u) >> 2u;
}
#endif

#ifdef STEP_PYR_RO
Texture2D<uint> srcTex : register(t0);
RWTexture2D<uint> dstTex : register(u0);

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
    int sx0 = ox * 2;
    int sx1 = min(srcW - 1, sx0 + 1);
    int sy0 = oy * 2;
    int sy1 = min(srcH - 1, sy0 + 1);

    uint a = srcTex.Load(int3(sx0 + srcPad, sy0 + srcPad, 0));
    uint b = srcTex.Load(int3(sx1 + srcPad, sy0 + srcPad, 0));
    uint c = srcTex.Load(int3(sx0 + srcPad, sy1 + srcPad, 0));
    uint d = srcTex.Load(int3(sx1 + srcPad, sy1 + srcPad, 0));
    dstTex[uint2(gx, gy)] = (a + b + c + d + 2u) >> 2u;
}
#endif

#ifdef STEP_BRIGHT_L0
Texture2D<uint> srcTex : register(t0);
ByteAddressBuffer metaRO : register(t1);
RWTexture2D<uint> dstTex : register(u0);

[numthreads(8, 8, 1)]
void csStepBrightL0(uint3 gid : SV_DispatchThreadID) {
    int dstW = p3;
    int dstH = p4;
    int dstPad = int(p5);
    int gx = int(gid.x);
    int gy = int(gid.y);
    int outW = dstW + 2 * dstPad;
    int outH = dstH + 2 * dstPad;
    if (gx >= outW || gy >= outH) return;

    uint pv = srcTex.Load(int3(gx, gy, 0));
    uint ratioMode = metaRO.Load(36u);
    uint scaleQ8 = metaRO.Load(40u);
    int delta = asint(metaRO.Load(44u));
    uint outV;
    if (ratioMode != 0u) {
        outV = min(255u, (pv * scaleQ8 + 128u) >> 8u);
    } else {
        outV = uint(clamp(int(pv) + delta, 0, 255));
    }
    dstTex[uint2(gx, gy)] = outV;
}
#endif

#ifdef STEP_MATCH_Q
Texture2D<uint> curTex : register(t0);
Texture2D<uint> prevTex : register(t1);
Texture2D<uint> adjPrevTex : register(t2);
ByteAddressBuffer metaRO : register(t3);
RWByteAddressBuffer qOut : register(u0);

groupshared uint sCur[64];
groupshared uint sRef[480]; // 20 rows x 24 cols
groupshared uint sBest[64];

[numthreads(64, 1, 1)]
void csStepMatchQ(uint3 groupId : SV_GroupID, uint tid : SV_GroupIndex) {
    uint tx = groupId.x;
    uint ty = groupId.y;
    uint c2 = uint(p0);
    uint r2 = uint(p1);
    uint pad2 = uint(p2);
    if (tx >= c2 || ty >= r2) return;

    int2 tcoord = int2(int(tx * 8u + pad2), int(ty * 8u + pad2));
    bool useAdj = (metaRO.Load(32u) != 0u);

    {
        uint px = tid & 7u;
        uint py = tid >> 3u;
        sCur[tid] = curTex.Load(int3(tcoord.x + int(px), tcoord.y + int(py), 0));
    }
    int2 rBase = tcoord - int2(8, 6);
    for (uint k = tid; k < 480u; k += 64u) {
        uint ry = k / 24u;
        uint rx = k - ry * 24u;
        int3 rc = int3(rBase.x + int(rx), rBase.y + int(ry), 0);
        sRef[k] = useAdj ? adjPrevTex.Load(rc) : prevTex.Load(rc);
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
    [unroll] for (uint stride = 32u; stride >= 1u; stride >>= 1u) {
        if (tid < stride) {
            uint o = sBest[tid + stride];
            if (o < sBest[tid]) sBest[tid] = o;
        }
        GroupMemoryBarrierWithGroupSync();
    }

    if (tid == 0u) {
        uint j = sBest[0] & 0xFFu;
        int bestDx = int(j % 17u) - 8;
        int bestDy = int(j / 17u) - 6;
        uint ux = uint(bestDx) & 0xFFu;
        uint uy = uint(bestDy) & 0xFFu;
        qOut.Store((ty * c2 + tx) * 4u, ux | (uy << 8u));
    }
}
#endif

#ifdef STEP_MATCH_H
Texture2D<uint> curTex : register(t0);
Texture2D<uint> prevTex : register(t1);
Texture2D<uint> adjPrevTex : register(t2);
ByteAddressBuffer metaRO : register(t3);
ByteAddressBuffer qIn : register(t4);
ByteAddressBuffer lastIn : register(t5);
RWByteAddressBuffer hOut : register(u0);

groupshared uint sCur[64];
groupshared uint sRef0[256]; // 16x16 covering [-4..+4]
groupshared uint sQ[4];
groupshared uint sLast;
groupshared uint sBest[64];

int signExt8(uint v) {
    int s = int(v & 0xFFu);
    return (s >= 128) ? (s - 256) : s;
}

uint sadTex8x8(int2 rcoord, bool useAdj) {
    uint sad = 0u;
    [loop] for (uint py = 0u; py < 8u; ++py) {
        uint cRow = py * 8u;
        int ry = rcoord.y + int(py);
        [unroll] for (uint px = 0u; px < 8u; ++px) {
            int3 rc = int3(rcoord.x + int(px), ry, 0);
            uint rv = useAdj ? adjPrevTex.Load(rc) : prevTex.Load(rc);
            sad += uint(abs(int(sCur[cRow + px]) - int(rv)));
        }
    }
    return sad;
}

[numthreads(64, 1, 1)]
void csStepMatchH(uint3 groupId : SV_GroupID, uint tid : SV_GroupIndex) {
    uint tx = groupId.x;
    uint ty = groupId.y;
    uint c1 = uint(p0);
    uint r1 = uint(p1);
    uint c2 = uint(p2);
    uint r2 = uint(p3);
    uint c0 = uint(p4);
    uint r0 = p5;
    uint pad1 = p6;
    uint hasLastStep = p7;
    if (tx >= c1 || ty >= r1) return;

    int2 tcoord = int2(int(tx * 8u + pad1), int(ty * 8u + pad1));
    bool useAdj = (metaRO.Load(32u) != 0u);

    {
        uint px = tid & 7u;
        uint py = tid >> 3u;
        sCur[tid] = curTex.Load(int3(tcoord.x + int(px), tcoord.y + int(py), 0));
    }
    int2 rBase = tcoord - int2(4, 4);
    for (uint k = tid; k < 256u; k += 64u) {
        uint ry = k >> 4u;
        uint rx = k & 15u;
        int3 rc = int3(rBase.x + int(rx), rBase.y + int(ry), 0);
        sRef0[k] = useAdj ? adjPrevTex.Load(rc) : prevTex.Load(rc);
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

    // 1. +-4 around (0, 0): orderIdx = 0..80 (100% groupshared!)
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

    // 2. +-1 around 4 nearest quarter results (x2): orderIdx = 81..116 (36 lanes in parallel!)
    if (tid < 36u) {
        uint n = tid / 9u;
        uint j = tid - n * 9u;
        uint qp = sQ[n];
        int cx = signExt8(qp) * 2;
        int cy = signExt8(qp >> 8u) * 2;
        if (!(cx >= -3 && cx <= 3 && cy >= -3 && cy <= 3)) {
            int dx = cx + int(j % 3u) - 1;
            int dy = cy + int(j / 3u) - 1;
            if (dx >= -20 && dx <= 20 && dy >= -20 && dy <= 20 &&
                !(dx >= -4 && dx <= 4 && dy >= -4 && dy <= 4)) {
                uint s = sadTex8x8(tcoord - int2(dx, dy), useAdj);
                uint cost = s + 2u * uint(abs(dx) + abs(dy));
                uint key = (cost << 8u) | (81u + tid);
                if (key < bestKey) bestKey = key;
            }
        }
    }

    // 3. +-3 around last step if accepted && |ldx|+|ldy| > 12: orderIdx = 117..165 (49 lanes!)
    if (hasLastStep != 0u && tid < 49u) {
        uint lp = sLast;
        bool lacc = ((lp >> 16u) & 1u) != 0u;
        int ldx = signExt8(lp);
        int ldy = signExt8(lp >> 8u);
        if (lacc && (abs(ldx) + abs(ldy) > 12)) {
            int lhx = (ldx >= 0) ? ((ldx + 1) / 2) : ((ldx - 1) / 2);
            int lhy = (ldy >= 0) ? ((ldy + 1) / 2) : ((ldy - 1) / 2);
            int dx = lhx + int(tid % 7u) - 3;
            int dy = lhy + int(tid / 7u) - 3;
            if (dx >= -20 && dx <= 20 && dy >= -20 && dy <= 20 &&
                !(dx >= -4 && dx <= 4 && dy >= -4 && dy <= 4)) {
                uint s = sadTex8x8(tcoord - int2(dx, dy), useAdj);
                uint cost = s + 2u * uint(abs(dx) + abs(dy));
                uint key = (cost << 8u) | (117u + tid);
                if (key < bestKey) bestKey = key;
            }
        }
    }

    sBest[tid] = bestKey;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint stride = 32u; stride >= 1u; stride >>= 1u) {
        if (tid < stride) {
            uint o = sBest[tid + stride];
            if (o < sBest[tid]) sBest[tid] = o;
        }
        GroupMemoryBarrierWithGroupSync();
    }

    if (tid == 0u) {
        uint idx = sBest[0] & 0xFFu;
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
Texture2D<uint> curTex : register(t0);
Texture2D<uint> prevTex : register(t1);
Texture2D<uint> adjPrevTex : register(t2);
ByteAddressBuffer metaRO : register(t3);
ByteAddressBuffer hIn : register(t4);
ByteAddressBuffer lastIn : register(t5);
RWByteAddressBuffer outTiles : register(u0);

groupshared int2 sCands[16];
groupshared uint sNCand0;
groupshared uint sNCand1;
groupshared uint sBestCost;
groupshared int2 sBestD;
groupshared uint sSad[64];

int signExt8(uint v) {
    int s = int(v & 0xFFu);
    return (s >= 128) ? (s - 256) : s;
}

[numthreads(64, 1, 1)]
void csStepMatchF(uint3 groupId : SV_GroupID, uint tid : SV_GroupIndex) {
    uint tx = groupId.x;
    uint ty = groupId.y;
    uint c0 = uint(p0);
    uint r0 = uint(p1);
    uint c1 = uint(p2);
    uint r1 = uint(p3);
    uint pad0 = uint(p4);
    uint hasLastStep = p5;
    if (tx >= c0 || ty >= r0) return;

    int2 tcoord = int2(int(tx * 8u + pad0), int(ty * 8u + pad0));
    bool useAdj = (metaRO.Load(32u) != 0u);
    int px = int(tid & 7u);
    int py = int(tid >> 3u);
    int curPix = int(curTex.Load(int3(tcoord.x + px, tcoord.y + py, 0)));

    if (tid == 0u) {
        uint n = 0u;
        sCands[n++] = int2(0, 0);
        if (hasLastStep != 0u) {
            uint lp = lastIn.Load((ty * c0 + tx) * 4u);
            if (((lp >> 16u) & 1u) != 0u) {
                int dx = clamp(signExt8(lp), -40, 40);
                int dy = clamp(signExt8(lp >> 8u), -40, 40);
                if (dx != 0 || dy != 0) sCands[n++] = int2(dx, dy);
            }
        }
        int hx0 = clamp((int(tx) - 1) >> 1, 0, int(c1) - 1);
        int hx1 = clamp((int(tx) + 1) >> 1, 0, int(c1) - 1);
        int hy0 = clamp((int(ty) - 1) >> 1, 0, int(r1) - 1);
        int hy1 = clamp((int(ty) + 1) >> 1, 0, int(r1) - 1);
        uint hidx[4] = {
            uint(hy0) * c1 + uint(hx0),
            uint(hy0) * c1 + uint(hx1),
            uint(hy1) * c1 + uint(hx0),
            uint(hy1) * c1 + uint(hx1)
        };
        [unroll] for (uint hi = 0u; hi < 4u; ++hi) {
            uint hp = hIn.Load(hidx[hi] * 4u);
            int dx = clamp(signExt8(hp) * 2, -40, 40);
            int dy = clamp(signExt8(hp >> 8u) * 2, -40, 40);
            bool seen = false;
            for (uint k = 0u; k < n; ++k) {
                if (sCands[k].x == dx && sCands[k].y == dy) { seen = true; break; }
            }
            if (!seen) sCands[n++] = int2(dx, dy);
        }
        sNCand0 = n;
        sBestCost = 0xFFFFFFFFu;
        sBestD = int2(0, 0);
    }
    GroupMemoryBarrierWithGroupSync();

    uint n0 = sNCand0;
    for (uint k = 0u; k < n0; ++k) {
        int2 d = sCands[k];
        int3 rc = int3(tcoord.x - d.x + px, tcoord.y - d.y + py, 0);
        int rv = int(useAdj ? adjPrevTex.Load(rc) : prevTex.Load(rc));
        sSad[tid] = uint(abs(curPix - rv));
        GroupMemoryBarrierWithGroupSync();
        if (tid < 32u) sSad[tid] += sSad[tid + 32u];
        GroupMemoryBarrierWithGroupSync();
        if (tid < 16u) sSad[tid] += sSad[tid + 16u];
        GroupMemoryBarrierWithGroupSync();
        if (tid < 8u) sSad[tid] += sSad[tid + 8u];
        GroupMemoryBarrierWithGroupSync();
        if (tid < 4u) sSad[tid] += sSad[tid + 4u];
        GroupMemoryBarrierWithGroupSync();
        if (tid < 2u) sSad[tid] += sSad[tid + 2u];
        GroupMemoryBarrierWithGroupSync();
        if (tid == 0u) {
            uint cost = (sSad[0] + sSad[1]) + uint(abs(d.x) + abs(d.y));
            if (cost < sBestCost) {
                sBestCost = cost;
                sBestD = d;
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (tid == 0u) {
        int bx = sBestD.x;
        int by = sBestD.y;
        uint n = n0;
        for (uint j = 0u; j < 9u; ++j) {
            if (j == 4u) continue;
            int dx = clamp(bx + int(j % 3u) - 1, -40, 40);
            int dy = clamp(by + int(j / 3u) - 1, -40, 40);
            bool seen = false;
            for (uint k = 0u; k < n; ++k) {
                if (sCands[k].x == dx && sCands[k].y == dy) { seen = true; break; }
            }
            if (!seen && n < 16u) sCands[n++] = int2(dx, dy);
        }
        sNCand1 = n;
    }
    GroupMemoryBarrierWithGroupSync();

    uint n1 = sNCand1;
    for (uint k = n0; k < n1; ++k) {
        int2 d = sCands[k];
        int3 rc = int3(tcoord.x - d.x + px, tcoord.y - d.y + py, 0);
        int rv = int(useAdj ? adjPrevTex.Load(rc) : prevTex.Load(rc));
        sSad[tid] = uint(abs(curPix - rv));
        GroupMemoryBarrierWithGroupSync();
        if (tid < 32u) sSad[tid] += sSad[tid + 32u];
        GroupMemoryBarrierWithGroupSync();
        if (tid < 16u) sSad[tid] += sSad[tid + 16u];
        GroupMemoryBarrierWithGroupSync();
        if (tid < 8u) sSad[tid] += sSad[tid + 8u];
        GroupMemoryBarrierWithGroupSync();
        if (tid < 4u) sSad[tid] += sSad[tid + 4u];
        GroupMemoryBarrierWithGroupSync();
        if (tid < 2u) sSad[tid] += sSad[tid + 2u];
        GroupMemoryBarrierWithGroupSync();
        if (tid == 0u) {
            uint cost = (sSad[0] + sSad[1]) + uint(abs(d.x) + abs(d.y));
            if (cost < sBestCost) {
                sBestCost = cost;
                sBestD = d;
            }
        }
    }

    if (tid == 0u) {
        uint ux = uint(clamp(sBestD.x, -127, 127)) & 0xFFu;
        uint uy = uint(clamp(sBestD.y, -127, 127)) & 0xFFu;
        uint ua = (sBestCost < 1024u) ? 1u : 0u;
        uint uc = min(sBestCost, 32767u);
        outTiles.Store((ty * c0 + tx) * 4u, ux | (uy << 8u) | (ua << 16u) | (uc << 17u));
    }
}
#endif
)hlsl";

class Engine {
public:
    static constexpr uint32_t kRing = 4u;
    static constexpr uint32_t kOutRing = 6u; // >= max in-flight Direct draws (3) + 2 recent reads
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
        cur_slot_ = 0;
        out_cur_slot_ = 0;
        prev_slot_ = 0;
        last_step_slot_ = 0;
        recent_count_ = 0;
        recent_slots_[0] = 0;
        recent_slots_[1] = 0;
    }

    ID3D12Resource* tile_buffer(uint32_t step_slot) const {
        return out_tiles_[step_slot % kOutRing].Get();
    }
    int recent_step_count() const { return recent_count_; }
    uint32_t recent_step_slot(int idx) const {
        return recent_slots_[(idx == 1 && recent_count_ >= 2) ? 1 : 0];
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

        // 0. Zero meta.lumaSum[slot]
        {
            cmd->SetComputeRootSignature(rs_zero_.Get());
            cmd->SetPipelineState(pso_zero_.Get());
            StepPC pc{};
            pc.p5 = slot;
            cmd->SetComputeRoot32BitConstants(0, 8, &pc, 0);
            cmd->SetComputeRootUnorderedAccessView(1, meta_buf_->GetGPUVirtualAddress());
            cmd->Dispatch(1, 1, 1);
            D3D12_RESOURCE_BARRIER bars[2]{
                uav_bar(meta_buf_.Get()),
                tr_bar(ring_[slot].l[0].Get(), ring_[slot].st[0], D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            };
            UINT nb = 1;
            if (ring_[slot].st[0] != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                ring_[slot].st[0] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                nb = 2;
            }
            cmd->ResourceBarrier(nb, bars);
        }

        // 1. RGB -> padded 8-bit L0 + atomic lumaSum
        {
            cmd->SetComputeRootSignature(rs_luma_.Get());
            cmd->SetPipelineState(pso_luma_.Get());
            StepPC pc{int32_t(w_[0]), int32_t(h_[0]), int32_t(kPad0), int32_t(y_offset), 0, slot, 0, 0};
            cmd->SetComputeRoot32BitConstants(0, 8, &pc, 0);
            cmd->SetComputeRootDescriptorTable(1, gpu_desc(kDescSrcCompactBase + (compact_slot % 3u)));
            cmd->SetComputeRootDescriptorTable(2, gpu_desc(desc_ring_uav(slot, 0)));
            cmd->SetComputeRootUnorderedAccessView(3, meta_buf_->GetGPUVirtualAddress());
            cmd->Dispatch((w_[0] + 2u * kPad0 + 7u) / 8u, (h_[0] + 2u * kPad0 + 7u) / 8u, 1u);
        }

        // 2a. L0 -> L1 + meanLuma + indirect BrightnessAdjust setup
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

        // 2b. L1 -> L2 (read-only meta not needed; transition meta -> INDIRECT | NON_PIXEL_SRV in parallel!)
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
                                    D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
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

            D3D12_RESOURCE_BARRIER b2 = tr_bar(ring_[slot].l[2].Get(), ring_[slot].st[2],
                                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            ring_[slot].st[2] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            cmd->ResourceBarrier(1, &b2);
        }

        if (do_match) {
            // 3. Indirect Brightness-Adjusted Prev Pyramid (0 workgroups when |meanDiff| <= 2!)
            {
                D3D12_RESOURCE_BARRIER b[3]{};
                UINT nb = 0;
                for (int lev = 0; lev < 3; ++lev) {
                    if (adj_.st[lev] != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                        b[nb++] = tr_bar(adj_.l[lev].Get(), adj_.st[lev], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        adj_.st[lev] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                    }
                }
                if (nb > 0) cmd->ResourceBarrier(nb, b);

                cmd->SetComputeRootSignature(rs_bright_.Get());
                cmd->SetPipelineState(pso_bright_.Get());
                StepPC pc0{int32_t(w_[0]), int32_t(h_[0]), int32_t(kPad0),
                           int32_t(w_[0]), int32_t(h_[0]), kPad0, 0u, 0u};
                cmd->SetComputeRoot32BitConstants(0, 8, &pc0, 0);
                cmd->SetComputeRootDescriptorTable(1, gpu_desc(desc_ring_srv(pslot, 0)));
                cmd->SetComputeRootShaderResourceView(2, meta_buf_->GetGPUVirtualAddress());
                cmd->SetComputeRootDescriptorTable(3, gpu_desc(desc_adj_uav(0)));
                cmd->ExecuteIndirect(dispatch_sig_.Get(), 1, meta_buf_.Get(), 48u, nullptr, 0);

                D3D12_RESOURCE_BARRIER b0 = tr_bar(adj_.l[0].Get(), adj_.st[0], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                adj_.st[0] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                cmd->ResourceBarrier(1, &b0);

                cmd->SetComputeRootSignature(rs_pyr_ro_.Get());
                cmd->SetPipelineState(pso_pyr_ro_.Get());
                StepPC pc1{int32_t(w_[0]), int32_t(h_[0]), int32_t(kPad0),
                           int32_t(w_[1]), int32_t(h_[1]), kPad1, 0u, 0u};
                cmd->SetComputeRoot32BitConstants(0, 8, &pc1, 0);
                cmd->SetComputeRootDescriptorTable(1, gpu_desc(desc_adj_srv(0)));
                cmd->SetComputeRootDescriptorTable(2, gpu_desc(desc_adj_uav(1)));
                cmd->ExecuteIndirect(dispatch_sig_.Get(), 1, meta_buf_.Get(), 64u, nullptr, 0);

                D3D12_RESOURCE_BARRIER b1 = tr_bar(adj_.l[1].Get(), adj_.st[1], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                adj_.st[1] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                cmd->ResourceBarrier(1, &b1);

                StepPC pc2{int32_t(w_[1]), int32_t(h_[1]), int32_t(kPad1),
                           int32_t(w_[2]), int32_t(h_[2]), kPad2, 0u, 0u};
                cmd->SetComputeRoot32BitConstants(0, 8, &pc2, 0);
                cmd->SetComputeRootDescriptorTable(1, gpu_desc(desc_adj_srv(1)));
                cmd->SetComputeRootDescriptorTable(2, gpu_desc(desc_adj_uav(2)));
                cmd->ExecuteIndirect(dispatch_sig_.Get(), 1, meta_buf_.Get(), 80u, nullptr, 0);

                D3D12_RESOURCE_BARRIER b2 = tr_bar(adj_.l[2].Get(), adj_.st[2], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                adj_.st[2] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                cmd->ResourceBarrier(1, &b2);
            }

            // 4. Quarter L2 match (1 workgroup per tile)
            {
                if (q_state_ != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                    auto b = tr_bar(q_buf_.Get(), q_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    q_state_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                    cmd->ResourceBarrier(1, &b);
                }
                cmd->SetComputeRootSignature(rs_match_q_.Get());
                cmd->SetPipelineState(pso_match_q_.Get());
                StepPC pc{int32_t(c_[2]), int32_t(r_[2]), int32_t(kPad2), 0, 0, 0u, 0u, 0u};
                cmd->SetComputeRoot32BitConstants(0, 8, &pc, 0);
                cmd->SetComputeRootDescriptorTable(1, gpu_desc(desc_ring_srv(slot, 2)));
                cmd->SetComputeRootDescriptorTable(2, gpu_desc(desc_ring_srv(pslot, 2)));
                cmd->SetComputeRootDescriptorTable(3, gpu_desc(desc_adj_srv(2)));
                cmd->SetComputeRootShaderResourceView(4, meta_buf_->GetGPUVirtualAddress());
                cmd->SetComputeRootUnorderedAccessView(5, q_buf_->GetGPUVirtualAddress());
                cmd->Dispatch(c_[2], r_[2], 1u);
            }

            // 5. Half L1 match (1 workgroup per tile)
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

                cmd->SetComputeRootSignature(rs_match_hf_.Get());
                cmd->SetPipelineState(pso_match_h_.Get());
                StepPC pc{int32_t(c_[1]), int32_t(r_[1]), int32_t(c_[2]), int32_t(r_[2]),
                          int32_t(c_[0]), r_[0], kPad1, has_last_step_ ? 1u : 0u};
                cmd->SetComputeRoot32BitConstants(0, 8, &pc, 0);
                cmd->SetComputeRootDescriptorTable(1, gpu_desc(desc_ring_srv(slot, 1)));
                cmd->SetComputeRootDescriptorTable(2, gpu_desc(desc_ring_srv(pslot, 1)));
                cmd->SetComputeRootDescriptorTable(3, gpu_desc(desc_adj_srv(1)));
                cmd->SetComputeRootShaderResourceView(4, meta_buf_->GetGPUVirtualAddress());
                cmd->SetComputeRootShaderResourceView(5, q_buf_->GetGPUVirtualAddress());
                cmd->SetComputeRootShaderResourceView(6, out_tiles_[last_step_slot_]->GetGPUVirtualAddress());
                cmd->SetComputeRootUnorderedAccessView(7, h_buf_->GetGPUVirtualAddress());
                cmd->Dispatch(c_[1], r_[1], 1u);
            }

            // 6. Full L0 match (1 workgroup per tile, 1 pixel per thread) -> out_tiles_[out_slot]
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

                cmd->SetPipelineState(pso_match_f_.Get());
                StepPC pc{int32_t(c_[0]), int32_t(r_[0]), int32_t(c_[1]), int32_t(r_[1]),
                          int32_t(kPad0), has_last_step_ ? 1u : 0u, 0u, 0u};
                cmd->SetComputeRoot32BitConstants(0, 8, &pc, 0);
                cmd->SetComputeRootDescriptorTable(1, gpu_desc(desc_ring_srv(slot, 0)));
                cmd->SetComputeRootDescriptorTable(2, gpu_desc(desc_ring_srv(pslot, 0)));
                cmd->SetComputeRootDescriptorTable(3, gpu_desc(desc_adj_srv(0)));
                cmd->SetComputeRootShaderResourceView(4, meta_buf_->GetGPUVirtualAddress());
                cmd->SetComputeRootShaderResourceView(5, h_buf_->GetGPUVirtualAddress());
                cmd->SetComputeRootShaderResourceView(6, out_tiles_[last_step_slot_]->GetGPUVirtualAddress());
                cmd->SetComputeRootUnorderedAccessView(7, out_tiles_[out_slot]->GetGPUVirtualAddress());
                cmd->Dispatch(c_[0], r_[0], 1u);

                // Transition out_tiles_[out_slot] -> COMMON (cross-queue Compute->Direct) or NON_PIXEL_SRV (same queue)
                // and meta_buf_ -> UNORDERED_ACCESS (ready for next frame!)
                const D3D12_RESOURCE_STATES out_dst = cross_queue_out
                    ? D3D12_RESOURCE_STATE_COMMON
                    : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                D3D12_RESOURCE_BARRIER fin[2]{
                    tr_bar(out_tiles_[out_slot].Get(), out_state_[out_slot], out_dst),
                    tr_bar(meta_buf_.Get(),
                           D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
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
            recent_slots_[1] = recent_slots_[0];
            recent_slots_[0] = out_slot;
            recent_count_ = std::min(2, recent_count_ + 1);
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

    static constexpr uint32_t kDescRingSrvBase = 0u;   // 4 * 3 = 12
    static constexpr uint32_t kDescRingUavBase = 12u;  // 4 * 3 = 12
    static constexpr uint32_t kDescAdjSrvBase = 24u;   // 3
    static constexpr uint32_t kDescAdjUavBase = 27u;   // 3
    static constexpr uint32_t kDescSrcCompactBase = 30u; // 3
    static constexpr uint32_t kDescTotal = 36u;

    static uint32_t desc_ring_srv(uint32_t slot, uint32_t lev) { return kDescRingSrvBase + (slot % kRing) * 3u + lev; }
    static uint32_t desc_ring_uav(uint32_t slot, uint32_t lev) { return kDescRingUavBase + (slot % kRing) * 3u + lev; }
    static uint32_t desc_adj_srv(uint32_t lev) { return kDescAdjSrvBase + lev; }
    static uint32_t desc_adj_uav(uint32_t lev) { return kDescAdjUavBase + lev; }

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

    ComPtr<ID3D12RootSignature> make_rs(const D3D12_ROOT_PARAMETER* params, UINT count) {
        D3D12_ROOT_SIGNATURE_DESC d{};
        d.NumParameters = count;
        d.pParameters = params;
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

        // ZeroSum: b0, u0(root)
        {
            D3D12_ROOT_PARAMETER ps[2] = {make_consts(), make_root_uav(0)};
            rs_zero_ = make_rs(ps, 2);
            pso_zero_ = make_pso(rs_zero_.Get(), compile_cs("csStepZeroSum", "STEP_ZERO_SUM").Get());
        }
        // Luma & Pyr: b0, t0(tbl), u0(tbl), u1(root)
        {
            D3D12_DESCRIPTOR_RANGE r0, r1;
            D3D12_ROOT_PARAMETER ps[4] = {make_consts(), make_srv_tbl(r0, 0), make_uav_tbl(r1, 0), make_root_uav(1)};
            rs_luma_ = make_rs(ps, 4);
            rs_pyr_ = rs_luma_;
            pso_luma_ = make_pso(rs_luma_.Get(), compile_cs("csStepLuma", "STEP_LUMA").Get());
            pso_pyr_ = make_pso(rs_pyr_.Get(), compile_cs("csStepPyr", "STEP_PYR").Get());
        }
        // PyrRO: b0, t0(tbl), u0(tbl)
        {
            D3D12_DESCRIPTOR_RANGE r0, r1;
            D3D12_ROOT_PARAMETER ps[3] = {make_consts(), make_srv_tbl(r0, 0), make_uav_tbl(r1, 0)};
            rs_pyr_ro_ = make_rs(ps, 3);
            pso_pyr_ro_ = make_pso(rs_pyr_ro_.Get(), compile_cs("csStepPyrRo", "STEP_PYR_RO").Get());
        }
        // BrightL0: b0, t0(tbl), t1(root), u0(tbl)
        {
            D3D12_DESCRIPTOR_RANGE r0, r1;
            D3D12_ROOT_PARAMETER ps[4] = {make_consts(), make_srv_tbl(r0, 0), make_root_srv(1), make_uav_tbl(r1, 0)};
            rs_bright_ = make_rs(ps, 4);
            pso_bright_ = make_pso(rs_bright_.Get(), compile_cs("csStepBrightL0", "STEP_BRIGHT_L0").Get());
        }
        // MatchQ: b0, t0(tbl), t1(tbl), t2(tbl), t3(root), u0(root)
        {
            D3D12_DESCRIPTOR_RANGE r0, r1, r2;
            D3D12_ROOT_PARAMETER ps[6] = {
                make_consts(), make_srv_tbl(r0, 0), make_srv_tbl(r1, 1), make_srv_tbl(r2, 2),
                make_root_srv(3), make_root_uav(0),
            };
            rs_match_q_ = make_rs(ps, 6);
            pso_match_q_ = make_pso(rs_match_q_.Get(), compile_cs("csStepMatchQ", "STEP_MATCH_Q").Get());
        }
        // MatchH & MatchF: b0, t0(tbl), t1(tbl), t2(tbl), t3(root), t4(root), t5(root), u0(root)
        {
            D3D12_DESCRIPTOR_RANGE r0, r1, r2;
            D3D12_ROOT_PARAMETER ps[8] = {
                make_consts(), make_srv_tbl(r0, 0), make_srv_tbl(r1, 1), make_srv_tbl(r2, 2),
                make_root_srv(3), make_root_srv(4), make_root_srv(5), make_root_uav(0),
            };
            rs_match_hf_ = make_rs(ps, 8);
            pso_match_h_ = make_pso(rs_match_hf_.Get(), compile_cs("csStepMatchH", "STEP_MATCH_H").Get());
            pso_match_f_ = make_pso(rs_match_hf_.Get(), compile_cs("csStepMatchF", "STEP_MATCH_F").Get());
        }

        // Dispatch command signature for ExecuteIndirect
        D3D12_INDIRECT_ARGUMENT_DESC arg{};
        arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        D3D12_COMMAND_SIGNATURE_DESC csd{};
        csd.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS);
        csd.NumArgumentDescs = 1;
        csd.pArgumentDescs = &arg;
        check(dev_->CreateCommandSignature(&csd, nullptr, IID_PPV_ARGS(&dispatch_sig_)), "CreateCommandSignature");
    }

    ComPtr<ID3D12Resource> make_r8_tex(uint32_t w, uint32_t h) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = h;
        d.DepthOrArraySize = d.MipLevels = d.SampleDesc.Count = 1;
        d.Format = DXGI_FORMAT_R8_UINT;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ComPtr<ID3D12Resource> r;
        check(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r)),
              "CreateCommittedResource(R8_UINT)");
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
        sd.Format = DXGI_FORMAT_R8_UINT;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        dev_->CreateShaderResourceView(tex, &sd, cpu_desc(srv_idx));

        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R8_UINT;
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
        for (uint32_t lev = 0; lev < 3u; ++lev) {
            adj_.l[lev] = make_r8_tex(w_[lev] + 2u * pads[lev], h_[lev] + 2u * pads[lev]);
            adj_.st[lev] = D3D12_RESOURCE_STATE_COMMON;
            make_r8_views(adj_.l[lev].Get(), desc_adj_srv(lev), desc_adj_uav(lev));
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
    ComPtr<ID3D12CommandSignature> dispatch_sig_;
    ComPtr<ID3D12RootSignature> rs_zero_, rs_luma_, rs_pyr_, rs_pyr_ro_, rs_bright_, rs_match_q_, rs_match_hf_;
    ComPtr<ID3D12PipelineState> pso_zero_, pso_luma_, pso_pyr_, pso_pyr_ro_, pso_bright_, pso_match_q_, pso_match_h_, pso_match_f_;

    PyrSlot ring_[kRing];
    PyrSlot adj_;
    ComPtr<ID3D12Resource> meta_buf_, q_buf_, h_buf_, out_tiles_[kOutRing];
    D3D12_RESOURCE_STATES q_state_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    D3D12_RESOURCE_STATES h_state_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    D3D12_RESOURCE_STATES out_state_[kOutRing] = {
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON,
    };

    bool has_prev_ = false;
    bool has_last_step_ = false;
    uint32_t cur_slot_ = 0;
    uint32_t out_cur_slot_ = 0;
    uint32_t prev_slot_ = 0;
    uint32_t last_step_slot_ = 0;
    int recent_count_ = 0;
    uint32_t recent_slots_[2] = {0, 0};
};

} // namespace dx12_flow_steps
