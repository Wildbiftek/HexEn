#version 460
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
#extension GL_EXT_control_flow_attributes : require
#extension GL_EXT_samplerless_texture_functions : require

// Console-grade Wave-64 FP16 Vulkan 1.4 fragment reconstruction with 100% r28 Apex Lock parity:
//   - Direct VK_KHR_dynamic_rendering color attachment output (HDR FP16 scRGB & SDR BGRA8)
//   - Push descriptors (VK_KHR_push_descriptor) + Unified Image Layouts (VK_IMAGE_LAYOUT_GENERAL)
//   - Reads transient compactImg & flowImg straight from on-chip VK_QCOM_tile_memory_heap GMEM
//   - Two-band continuous Async + r28 color-guided disocclusion parity + Surface Lock + HUD Guard
layout(push_constant) uniform FramePC {
    ivec2 sourceSize;
    ivec2 outputSize;
    int action;
    int hdrMode;
    float white;
    int reserved;
    vec2 displacement;
    float editGain;
    float ageWeight;
    ivec2 origin;
    int lockMode;
    int regional;
    ivec2 grid1;
    ivec2 grid2;
    int splitX;
    int splitMode;
    ivec2 viewPad;
} pc;

layout(set = 0, binding = 0) uniform texture2D sourceTex;
layout(set = 0, binding = 1) uniform texture2D tiledGuide;
layout(set = 0, binding = 2) uniform texture2D tiledEdit;
layout(set = 0, binding = 3) uniform texture2D compactImg;
layout(set = 0, binding = 4) uniform texture2D flowImg;
layout(set = 0, binding = 6, std140) uniform FoveaUBO {
    vec4 g1x0; vec4 g1x1;
    vec4 g1y0; vec4 g1y1;
    vec4 g2x0; vec4 g2x1;
    vec4 g2y0; vec4 g2y1;
} fovea;
#ifdef APEX_SLIP_WARP
layout(set = 0, binding = 5, std140) uniform WarpUBO {
    uvec4 shifts[4];       // 15 packed Q6 int16 (dx, dy) half-step shifts + 1 pad
    uint warpMask;         // bits 0..14 regions, bit 15 active, bit 16 uniform, bit 17 separate, bit 19 hold
    uint stepCols;
    uint stepRows;
    uint holdEnabled;
    uvec4 holdBits[32];    // 128 uint32 words = 4096 tile hold bits (80x45 = 3600)
} warp;
#endif

layout(location = 0) out vec4 outColor;

#ifdef APEX_SLIP_WARP
int tileIndex(ivec2 p) {
    ivec2 cell = clamp(ivec2((vec2(p) * vec2(5.0, 3.0) + 0.25) / vec2(pc.sourceSize)), ivec2(0), ivec2(4, 2));
    return cell.x + 5 * cell.y;
}

vec2 shiftAt(int idx) {
    int word = int(warp.shifts[idx >> 2][idx & 3]);
    return vec2(float(bitfieldExtract(word, 0, 16)), float(bitfieldExtract(word, 16, 16))) * (1.0 / 64.0);
}

bool tileHeld(vec2 px, ivec2 grid, ivec2 fit) {
    vec2 c = vec2(grid - fit) * 0.5 + ((px + 0.5) * vec2(fit)) / vec2(pc.sourceSize) - 0.5;
    ivec2 ic = clamp(ivec2(floor(c + 0.5002)), ivec2(0), grid - 1);
    ivec2 t = clamp(ic >> 3, ivec2(0), ivec2(max(1, int(warp.stepCols)) - 1, max(1, int(warp.stepRows)) - 1));
    uint bitIdx = uint(t.y) * warp.stepCols + uint(t.x);
    uint wordIdx = bitIdx >> 5u;
    if (wordIdx >= 128u) return false;
    uint word = warp.holdBits[wordIdx >> 2u][wordIdx & 3u];
    return ((word >> (bitIdx & 31u)) & 1u) != 0u;
}

// Exact port of DX12 Slipstream projectCameraRaw() (native/hybrid_shader.hpp):
// zero-history single-draw fractional half-step projection with depth-layer boundary protection.
vec2 projectCameraRaw(ivec2 p) {
    vec2 maxPt = vec2(pc.sourceSize - 1);
    if ((warp.warpMask & 0x10000u) != 0u) {
        vec2 uniformPoint = vec2(p) - shiftAt(0);
        return (any(lessThan(uniformPoint, vec2(0.0))) || any(greaterThan(uniformPoint, maxPt)))
            ? vec2(p) : uniformPoint;
    }
    int idx = tileIndex(p);
    if ((warp.warpMask & (1u << uint(idx))) == 0u) return vec2(p);
    vec2 center = shiftAt(idx);
    if ((warp.warpMask & 0x20000u) != 0u) {
        vec2 pointOnLayer = vec2(p) - center;
        if (any(lessThan(pointOnLayer, vec2(0.0))) || any(greaterThan(pointOnLayer, maxPt))) return vec2(p);
        ivec2 low = ivec2(floor(pointOnLayer));
        ivec2 high = ivec2(ceil(pointOnLayer));
        if (tileIndex(low) == idx && tileIndex(high) == idx) return pointOnLayer;
        [[unroll]] for (int tap = 0; tap < 4; ++tap) {
            int other = tileIndex(ivec2((tap & 1) != 0 ? high.x : low.x, (tap & 2) != 0 ? high.y : low.y));
            if ((warp.warpMask & (1u << uint(other))) == 0u || any(notEqual(shiftAt(other), center))) {
                return vec2(p);
            }
        }
        return pointOnLayer;
    }
    vec2 gridPos = clamp((vec2(p) + 0.5) * vec2(5.0, 3.0) / vec2(pc.sourceSize) - 0.5, vec2(0.0), vec2(4.0, 2.0));
    ivec2 st = min(ivec2(gridPos), ivec2(3, 1));
    vec2 f = gridPos - vec2(st);
    vec2 delta = vec2(0.0);
    float centerLimit = 1.0 + 0.12 * dot(center, center);
    [[unroll]] for (int i = 0; i < 4; ++i) {
        int j = st.x + 5 * st.y + (i & 1) + 5 * (i >> 1);
        vec2 d = shiftAt(j) - center;
        float w = ((i & 1) != 0 ? f.x : (1.0 - f.x)) * ((i & 2) != 0 ? f.y : (1.0 - f.y));
        if ((warp.warpMask & (1u << uint(j))) != 0u && dot(d, d) <= centerLimit) {
            delta += w * d;
        }
    }
    vec2 q = vec2(p) - (center + delta);
    if (any(lessThan(q, vec2(0.0))) || any(greaterThan(q, maxPt))) return vec2(p);
    ivec2 a = ivec2(floor(q));
    ivec2 b = ivec2(ceil(q));
    uint mask = (1u << uint(tileIndex(a))) | (1u << uint(tileIndex(b))) |
                (1u << uint(tileIndex(ivec2(a.x, b.y)))) | (1u << uint(tileIndex(ivec2(b.x, a.y))));
    if ((warp.warpMask & mask) != mask) return vec2(p);
    if (mask != (1u << uint(idx))) {
        [[unroll]] for (int t = 0; t < 4; ++t) {
            ivec2 tap = ivec2((t & 1) != 0 ? b.x : a.x, (t & 2) != 0 ? b.y : a.y);
            vec2 diff = shiftAt(tileIndex(tap)) - center;
            if (dot(diff, diff) > centerLimit) return vec2(p);
        }
    }
    return q;
}

vec2 projectCamera(ivec2 p, ivec2 grid, ivec2 fit) {
    vec2 q = projectCameraRaw(p);
    if ((warp.warpMask & 0x80000u) != 0u && warp.holdEnabled != 0u &&
        any(notEqual(q, vec2(p))) && (tileHeld(vec2(p), grid, fit) || tileHeld(q, grid, fit))) {
        return vec2(p);
    }
    return q;
}
#endif

vec3 perceptF32(vec3 v, float invWhite) {
    vec3 x = max(v * invWhite, vec3(0.0));
    vec3 t = min(x, vec3(1.0) - vec3(0.0625) / max(x - vec3(0.5), vec3(0.25)));
    return min(12.92 * t, 1.138 * sqrt(t) - 0.138 * t);
}

vec3 invCurve(vec3 p) {
    return p * p * (0.758 + 0.242 * p);
}

float fovAxis(vec4 a0, vec4 a1, float x, bool inv) {
    if (inv) x -= a0.z;
    float edge = clamp(x, a0.x, a0.y);
    float d = x - edge;
    float k = (d < 0.0) ? a1.x : a1.y;
    return edge + d / (1.0 + (inv ? -k : k) * abs(d)) + (inv ? 0.0 : a0.z);
}

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
#ifdef APEX_SLIP_WARP
    ivec2 grid = pc.grid2;
    ivec2 fit = min(grid, (pc.sourceSize * grid.yx + pc.sourceSize.yx / 2) / pc.sourceSize.yx);
    vec2 projected = vec2(p);
    if ((warp.warpMask & 0x8000u) != 0u) {
        projected = projectCamera(p, grid, fit);
    }
    vec3 base;
    if (all(equal(projected, floor(projected)))) {
        base = texelFetch(sourceTex, ivec2(projected) + pc.origin, 0).rgb;
    } else {
        // Explicit 4-tap linear HDR/SDR blend keeps half-pixel phase exact across bright HDR edges & odd crops.
        ivec2 lo = ivec2(floor(projected)) + pc.origin;
        ivec2 hi = ivec2(ceil(projected)) + pc.origin;
        vec2 f = fract(projected);
        vec3 top = mix(texelFetch(sourceTex, lo, 0).rgb, texelFetch(sourceTex, ivec2(hi.x, lo.y), 0).rgb, f.x);
        vec3 bottom = mix(texelFetch(sourceTex, ivec2(lo.x, hi.y), 0).rgb, texelFetch(sourceTex, hi, 0).rgb, f.x);
        base = mix(top, bottom, f.y);
    }
#else
    vec3 base = texelFetch(sourceTex, p + pc.origin, 0).rgb;
#endif

    if (pc.action == 0) {
        outColor = vec4(base, 1.0);
        return;
    }

    // Split / cursor comparison divider (exact match to DX12 hybrid_shader.hpp).
    if (pc.splitMode >= 1 && pc.splitMode <= 4 && pc.splitX > 0 && pc.splitX < pc.outputSize.x) {
        if (p.x == pc.splitX - 1) {
            outColor = (pc.hdrMode != 0) ? vec4(vec3(0.007, 0.009, 0.015) * pc.white, 1.0)
                                         : vec4(20.0 / 255.0, 24.0 / 255.0, 32.0 / 255.0, 1.0);
            return;
        }
        if (p.x == pc.splitX) {
            outColor = (pc.hdrMode != 0) ? vec4(vec3(0.085, 0.700, 1.0) * pc.white, 1.0)
                                         : vec4(82.0 / 255.0, 218.0 / 255.0, 1.0, 1.0);
            return;
        }
        if (p.x < pc.splitX) {
            outColor = vec4(base, 1.0);
            return;
        }
    }

    float invWhite = 1.0 / max(pc.white, 1e-4);
    vec3 nativeP = (pc.hdrMode != 0) ? perceptF32(base, invWhite) : base;
    f16vec3 nativeP16 = f16vec3(nativeP);

#ifdef APEX_SLIP_WARP
    vec2 screenPt = projected;
#else
    ivec2 grid = pc.grid2;
    ivec2 fit = min(grid, (pc.sourceSize * grid.yx + pc.sourceSize.yx / 2) / pc.sourceSize.yx);
    vec2 screenPt = vec2(p);
#endif
    vec2 coord;
    if (fovea.g2x1.z > 0.0 && fovea.g2y1.z > 0.0) {
        coord = vec2(fovea.g2x1.w, fovea.g2y1.w) +
                vec2(fovAxis(fovea.g2x0, fovea.g2x1, (screenPt.x + 0.5) * fovea.g2x0.w / float(pc.sourceSize.x), false),
                     fovAxis(fovea.g2y0, fovea.g2y1, (screenPt.y + 0.5) * fovea.g2y0.w / float(pc.sourceSize.y), false)) - 0.5;
    } else {
        coord = vec2(grid - fit) * 0.5 + (screenPt + 0.5) * (vec2(fit) / vec2(pc.sourceSize)) - 0.5;
    }

    ivec2 cell = clamp(ivec2(floor(coord + 0.5)), ivec2(0), grid - 1);
    coord -= pc.displacement;
    if ((pc.regional & 4) != 0) {
        coord -= texelFetch(flowImg, ((pc.reserved & 4) != 0) ? (cell >> 3) : (cell >> 4), 0).xy;
    }

    bool contAsync = (pc.regional & 8) != 0;
    float16_t borderKeep = 1.0hf;
    if (!contAsync) {
        if (coord.x < -0.5 || coord.y < -0.5 || coord.x > float(grid.x) - 0.5 || coord.y > float(grid.y) - 0.5) {
            outColor = vec4(base, 1.0);
            return;
        }
    } else {
        vec2 oob = max(vec2(0.0), max(-coord, coord - vec2(grid - 1)));
        borderKeep = float16_t(clamp(1.0 - max(oob.x, oob.y) * 0.25, 0.0, 1.0));
    }

    coord = clamp(coord, vec2(0.0), vec2(grid - 1));
    ivec2 start = ivec2(coord);
    f16vec2 fracXY = f16vec2(coord - vec2(start));

    int yOff = ((pc.reserved & 2) != 0) ? 0 : pc.grid1.y;
    f16vec3 now16 = f16vec3(texelFetch(compactImg, ivec2(cell.x, cell.y + yOff), 0).rgb);

    float16_t total = 0.0hf;
    float16_t best = 0.0hf;
    f16vec3 sum = f16vec3(0.0hf);
    float16_t mismatch = 3.0hf;
    float16_t visible = 0.0hf;

    // 4-tap Joint Bilateral Upsample in native FP16 registers (2x Adreno ALU rate).
    bool residentGuide = (pc.regional & 256) != 0;
    [[unroll]] for (int k = 0; k < 4; ++k) {
        ivec2 q = ivec2(k & 1, k >> 1);
        ivec2 uv = min(start + q, grid - 1);
        f16vec4 saved = residentGuide
            ? f16vec4(texelFetch(compactImg, ivec2(uv.x, uv.y + yOff), 0).rgb, 1.0hf)
            : f16vec4(texelFetch(tiledGuide, uv, 0));
        f16vec3 diff = (nativeP16 - saved.rgb) * 7.4161985hf;
        float16_t pmax = max(max(max(nativeP16.x, nativeP16.y), nativeP16.z),
                             max(max(saved.x, saved.y), saved.z));
        float16_t lden = 1.0hf + 0.9hf * max(0.0hf, pmax - 0.25hf);
        float16_t lden2 = lden * lden;
        float16_t range = lden2 / (lden2 + dot(diff, diff));
        f16vec2 sp = mix(f16vec2(1.0hf) - fracXY, fracXY, f16vec2(q));
        if ((pc.regional & 1) != 0 && saved.a < 0.5hf) continue;
        f16vec3 md = abs(now16 - saved.rgb);
        mismatch = min(mismatch, md.x + md.y + md.z);
        visible += saved.a * sp.x * sp.y;
        float16_t wt = sp.x * sp.y * range;
        sum += f16vec3(texelFetch(tiledEdit, uv, 0).rgb) * wt;
        best = max(best, range);
        total += wt;
    }

    vec3 delta = vec3(0.0);
    if (!contAsync) {
        if (total <= 0.0hf) {
            outColor = vec4(base, 1.0);
            return;
        }
        float16_t conf = clamp(3.5hf * total, 0.0hf, 1.0hf) *
                         ((pc.lockMode == 2) ? (best * best) : (pc.lockMode != 0 ? best : 1.0hf));
        if ((pc.regional & 1) != 0) {
            conf *= smoothstep(0.5hf, 1.0hf, visible) * (1.0hf - smoothstep(0.28hf, 0.50hf, mismatch));
        }
        vec3 d3 = vec3(sum) * (pc.editGain * pc.ageWeight) / (float(total) + 1e-6);
        float lum = dot(d3, vec3(0.25, 0.5, 0.25));
        float cf = float(conf);
        delta = mix(vec3(lum), d3, pc.lockMode != 0 ? cf : 1.0) * cf;
    } else {
        float16_t conf = 0.0hf;
        if (total > 0.0hf) {
            conf = clamp(3.5hf * total, 0.0hf, 1.0hf) *
                   ((pc.lockMode == 2) ? (best * best) : (pc.lockMode != 0 ? best : 1.0hf)) * borderKeep;
            if ((pc.regional & 1) != 0) {
                conf *= smoothstep(0.5hf, 1.0hf, visible) * (1.0hf - smoothstep(0.28hf, 0.50hf, mismatch));
            }
        }
        float16_t detailW = ((pc.regional & 16) != 0) ? 0.0hf : conf;
        f16vec3 detailRaw = (total > 0.0hf) ? (sum / (total + 1e-4hf)) : f16vec3(0.0hf);
        float16_t detailLum = dot(detailRaw, f16vec3(0.25hf, 0.5hf, 0.25hf));
        f16vec3 detailPart = mix(f16vec3(detailLum), detailRaw, pc.lockMode != 0 ? detailW : 1.0hf) * detailW;

        f16vec3 ambPart = f16vec3(0.0hf);
        if (detailW < 0.98hf) {
            // r28 color-guided disocclusion parity (8-tap ambient + color-guided JB fill).
            ivec2 astep = max(ivec2(3, 3), grid / 32);
            ivec2 awide = max(ivec2(6, 5), grid / 20);
            f16vec3 ambSum = f16vec3(0.0hf);
            f16vec3 jbSum = f16vec3(0.0hf);
            float16_t jbW = 0.0hf;
            [[unroll]] for (int ak = 0; ak < 8; ++ak) {
                ivec2 aoff = (ak < 4)
                    ? ((ak == 0) ? ivec2(-astep.x, 0) : (ak == 1) ? ivec2(astep.x, 0)
                                 : (ak == 2) ? ivec2(0, -astep.y) : ivec2(0, astep.y))
                    : ivec2(((ak & 1) != 0) ? awide.x : -awide.x, ((ak & 2) != 0) ? awide.y : -awide.y);
                ivec2 auv = clamp(start + aoff, ivec2(0), grid - 1);
                f16vec3 ae = f16vec3(texelFetch(tiledEdit, auv, 0).rgb);
                f16vec4 ag = residentGuide
                    ? f16vec4(texelFetch(compactImg, ivec2(auv.x, auv.y + yOff), 0).rgb, 1.0hf)
                    : f16vec4(texelFetch(tiledGuide, auv, 0));
                ambSum += ae;
                if ((pc.regional & 16) == 0 && ag.a > 0.5hf) {
                    f16vec3 dcol = abs(nativeP16 - ag.rgb);
                    float16_t cd = dcol.x + dcol.y + dcol.z;
                    if (cd < 0.20hf) {
                        float16_t wt = ((ak < 4) ? 1.4hf : 0.9hf) / (1.0hf + 130.0hf * cd * cd);
                        jbSum += ae * wt;
                        jbW += wt;
                    }
                }
            }
            f16vec3 ambRaw = ambSum * 0.125hf;
            float16_t ambLum = dot(ambRaw, f16vec3(0.25hf, 0.5hf, 0.25hf));
            f16vec3 fillRaw = mix(f16vec3(ambLum), ambRaw, 0.32hf) * 0.78hf;
            if (jbW > 0.12hf) {
                f16vec3 jbRaw = (jbSum / jbW) * 0.92hf;
                float16_t jbc = clamp(jbW * 0.90hf, 0.0hf, 1.0hf);
                fillRaw = mix(fillRaw, jbRaw, jbc);
            }
            ambPart = fillRaw * (1.0hf - detailW);
        }
        delta = vec3(detailPart + ambPart) * (pc.editGain * pc.ageWeight);
    }

    float peak = (pc.hdrMode != 0)
        ? clamp(max(max(base.x, base.y), base.z) * invWhite, 0.0, 512.0)
        : max(max(base.x, base.y), base.z);
    vec3 relit;
    if (pc.hdrMode != 0) {
        float gain = (peak <= 1.0) ? 1.0 : min(2.0, sqrt(peak)) / (1.0 + 0.35 * (peak - 1.0));
        relit = max(min(vec3(0.0), base), base + pc.white * gain * (invCurve(max(vec3(0.0), nativeP + delta)) - invCurve(nativeP)));
    } else {
        relit = clamp(base + delta, 0.0, 1.0);
    }

    // HUD Text Guard (HDR + SDR parity, thin-stroke + HDR linear contrast).
    if ((pc.regional & 2) != 0) {
        float protect = 0.0;
        float hudNeutral = 0.0;
        if (pc.hdrMode != 0) {
            if (peak > 0.60) {
                float mn = max(0.0, min(min(base.x, base.y), base.z) * invWhite);
                hudNeutral = clamp((0.25 - max(0.0, peak - mn)) / 0.20, 0.0, 1.0);
                protect = max(hudNeutral * clamp((peak - 0.60) / 0.35, 0.0, 1.0),
                              clamp((peak - 0.85) / 0.15, 0.0, 1.0));
            }
        } else if (peak > 205.0 / 255.0) {
            float mn = min(min(base.x, base.y), base.z);
            float wb = clamp((peak - 205.0 / 255.0) * (255.0 / 42.0), 0.0, 1.0);
            hudNeutral = clamp((48.0 / 255.0 - (peak - mn)) * (255.0 / 36.0), 0.0, 1.0);
            float wp = clamp((peak - 238.0 / 255.0) * (255.0 / 17.0), 0.0, 1.0);
            protect = max(wb * hudNeutral, wp);
        }
        if (protect > 0.0 && (pc.regional & 32) == 0) {
            ivec2 hstep = max(ivec2(2, 2), (14 * fit + pc.sourceSize / 2) / pc.sourceSize);
            ivec2 dstep = max(ivec2(2, 2), (10 * fit + pc.sourceSize / 2) / pc.sourceSize);
            f16vec3 hcL = f16vec3(texelFetch(compactImg, ivec2(max(0, cell.x - hstep.x), cell.y + yOff), 0).rgb);
            f16vec3 hcR = f16vec3(texelFetch(compactImg, ivec2(min(grid.x - 1, cell.x + hstep.x), cell.y + yOff), 0).rgb);
            f16vec3 hcU = f16vec3(texelFetch(compactImg, ivec2(cell.x, max(0, cell.y - hstep.y) + yOff), 0).rgb);
            f16vec3 hcD = f16vec3(texelFetch(compactImg, ivec2(cell.x, min(grid.y - 1, cell.y + hstep.y) + yOff), 0).rgb);
            float pL = float(max(max(hcL.x, hcL.y), hcL.z));
            float pR = float(max(max(hcR.x, hcR.y), hcR.z));
            float pU = float(max(max(hcU.x, hcU.y), hcU.z));
            float pD = float(max(max(hcD.x, hcD.y), hcD.z));
            float low = min(max(pL, pR), max(pU, pD));
            float minAx = min(min(pL, pR), min(pU, pD));
            float p01 = (pc.hdrMode != 0) ? max(max(nativeP.x, nativeP.y), nativeP.z) : peak;
            float pLin = (pc.hdrMode != 0) ? (p01 * p01 * (0.758 + 0.242 * p01)) : p01;
            float axDiff = pLin - ((pc.hdrMode != 0) ? (low * low * (0.758 + 0.242 * low)) : low);
            float minDiff = pLin - ((pc.hdrMode != 0) ? (minAx * minAx * (0.758 + 0.242 * minAx)) : minAx);
            if (minDiff > 0.05 && axDiff < 0.16) {
                f16vec3 hcUL = f16vec3(texelFetch(compactImg, ivec2(max(0, cell.x - dstep.x), max(0, cell.y - dstep.y) + yOff), 0).rgb);
                f16vec3 hcDR = f16vec3(texelFetch(compactImg, ivec2(min(grid.x - 1, cell.x + dstep.x), min(grid.y - 1, cell.y + dstep.y) + yOff), 0).rgb);
                f16vec3 hcUR = f16vec3(texelFetch(compactImg, ivec2(min(grid.x - 1, cell.x + dstep.x), max(0, cell.y - dstep.y) + yOff), 0).rgb);
                f16vec3 hcDL = f16vec3(texelFetch(compactImg, ivec2(max(0, cell.x - dstep.x), min(grid.y - 1, cell.y + dstep.y) + yOff), 0).rgb);
                f16vec3 hcL1 = f16vec3(texelFetch(compactImg, ivec2(max(0, cell.x - 1), cell.y + yOff), 0).rgb);
                f16vec3 hcR1 = f16vec3(texelFetch(compactImg, ivec2(min(grid.x - 1, cell.x + 1), cell.y + yOff), 0).rgb);
                f16vec3 hcU1 = f16vec3(texelFetch(compactImg, ivec2(cell.x, max(0, cell.y - 1) + yOff), 0).rgb);
                f16vec3 hcD1 = f16vec3(texelFetch(compactImg, ivec2(cell.x, min(grid.y - 1, cell.y + 1) + yOff), 0).rgb);
                float pUL = float(max(max(hcUL.x, hcUL.y), hcUL.z));
                float pDR = float(max(max(hcDR.x, hcDR.y), hcDR.z));
                float pUR = float(max(max(hcUR.x, hcUR.y), hcUR.z));
                float pDL = float(max(max(hcDL.x, hcDL.y), hcDL.z));
                float pL1 = float(max(max(hcL1.x, hcL1.y), hcL1.z));
                float pR1 = float(max(max(hcR1.x, hcR1.y), hcR1.z));
                float pU1 = float(max(max(hcU1.x, hcU1.y), hcU1.z));
                float pD1 = float(max(max(hcD1.x, hcD1.y), hcD1.z));
                float lowDg = min(max(pUL, pDR), max(pUR, pDL));
                float low1  = min(max(pL1, pR1), max(pU1, pD1));
                low = min(low, min(lowDg, low1));
            }
            float hdiff = pLin - ((pc.hdrMode != 0) ? (low * low * (0.758 + 0.242 * low)) : low);
            protect *= clamp((hdiff - 0.06) / 0.10, 0.0, 1.0);
        }
        if (protect > 0.0) {
            relit = mix(relit, base, 0.88 * protect);
        }
    }

    int xray = (pc.regional >> 6) & 3;
    if (xray == 1) {
        if (pc.hdrMode != 0) {
            vec3 xd = (relit - base) * invWhite;
            relit = clamp(vec3(0.214) + xd * 4.0, 0.0, 1.5) * pc.white;
        } else {
            relit = clamp(vec3(128.0 / 255.0) + (relit - base) * 4.0, 0.0, 1.0);
        }
    } else if (xray == 2) {
        if (pc.hdrMode != 0) {
            float sil = clamp(dot(base, vec3(0.2126, 0.7152, 0.0722)) * invWhite * 0.08, 0.0, 0.40);
            float dl = dot(relit - base, vec3(0.25, 0.50, 0.25)) * invWhite;
            float ao = clamp(-dl * 8.0, 0.0, 1.0);
            float bn = clamp( dl * 8.0, 0.0, 1.0);
            relit = (vec3(sil) + ao * vec3(0.03, 0.55, 1.0) + bn * vec3(1.0, 0.45, 0.04)) * pc.white;
        } else {
            float sil = 0.22 * dot(base, vec3(0.299, 0.587, 0.114));
            float dl = dot(relit - base, vec3(0.25, 0.50, 0.25)) * (255.0 / 16.0);
            float ao = clamp(-dl, 0.0, 1.0);
            float bn = clamp( dl, 0.0, 1.0);
            relit = clamp(vec3(sil) + ao * vec3(25.0 / 255.0, 190.0 / 255.0, 1.0)
                                    + bn * vec3(1.0, 175.0 / 255.0, 30.0 / 255.0), 0.0, 1.0);
        }
    }

    outColor = (pc.action == 7) ? vec4(relit, 1.0) : vec4(relit - base, 0.0);
}
