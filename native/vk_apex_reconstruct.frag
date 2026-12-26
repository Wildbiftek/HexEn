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
layout(set = 0, binding = 3, rgba16f) readonly uniform image2D compactImg;
layout(set = 0, binding = 4, rgba16f) readonly uniform image2D flowImg;

layout(location = 0) out vec4 outColor;

vec3 perceptF32(vec3 v, float invWhite) {
    vec3 x = max(v * invWhite, vec3(0.0));
    vec3 t = min(x, vec3(1.0) - vec3(0.0625) / max(x - vec3(0.5), vec3(0.25)));
    return min(12.92 * t, 1.138 * sqrt(t) - 0.138 * t);
}

vec3 invCurve(vec3 p) {
    return p * p * (0.758 + 0.242 * p);
}

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec3 base = texelFetch(sourceTex, p + pc.origin, 0).rgb;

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

    ivec2 grid = pc.grid2;
    ivec2 fit = min(grid, (pc.sourceSize * grid.yx + pc.sourceSize.yx / 2) / pc.sourceSize.yx);
    vec2 coord = vec2(grid - fit) * 0.5 + (vec2(p) + 0.5) * (vec2(fit) / vec2(pc.sourceSize)) - 0.5;

    ivec2 cell = clamp(ivec2(floor(coord + 0.5)), ivec2(0), grid - 1);
    coord -= pc.displacement;
    if ((pc.regional & 4) != 0) {
        coord -= imageLoad(flowImg, cell / 16).xy;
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
    f16vec3 now16 = f16vec3(imageLoad(compactImg, ivec2(cell.x, cell.y + yOff)).rgb);

    float16_t total = 0.0hf;
    float16_t best = 0.0hf;
    f16vec3 sum = f16vec3(0.0hf);
    float16_t mismatch = 3.0hf;
    float16_t visible = 0.0hf;

    // 4-tap Joint Bilateral Upsample in native FP16 registers (2x Adreno ALU rate).
    [[unroll]] for (int k = 0; k < 4; ++k) {
        ivec2 q = ivec2(k & 1, k >> 1);
        ivec2 uv = min(start + q, grid - 1);
        f16vec4 saved = f16vec4(texelFetch(tiledGuide, uv, 0));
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
                f16vec4 ag = f16vec4(texelFetch(tiledGuide, auv, 0));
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
            f16vec3 hcL = f16vec3(imageLoad(compactImg, ivec2(max(0, cell.x - hstep.x), cell.y + yOff)).rgb);
            f16vec3 hcR = f16vec3(imageLoad(compactImg, ivec2(min(grid.x - 1, cell.x + hstep.x), cell.y + yOff)).rgb);
            f16vec3 hcU = f16vec3(imageLoad(compactImg, ivec2(cell.x, max(0, cell.y - hstep.y) + yOff)).rgb);
            f16vec3 hcD = f16vec3(imageLoad(compactImg, ivec2(cell.x, min(grid.y - 1, cell.y + hstep.y) + yOff)).rgb);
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
                f16vec3 hcUL = f16vec3(imageLoad(compactImg, ivec2(max(0, cell.x - dstep.x), max(0, cell.y - dstep.y) + yOff)).rgb);
                f16vec3 hcDR = f16vec3(imageLoad(compactImg, ivec2(min(grid.x - 1, cell.x + dstep.x), min(grid.y - 1, cell.y + dstep.y) + yOff)).rgb);
                f16vec3 hcUR = f16vec3(imageLoad(compactImg, ivec2(min(grid.x - 1, cell.x + dstep.x), max(0, cell.y - dstep.y) + yOff)).rgb);
                f16vec3 hcDL = f16vec3(imageLoad(compactImg, ivec2(max(0, cell.x - dstep.x), min(grid.y - 1, cell.y + dstep.y) + yOff)).rgb);
                f16vec3 hcL1 = f16vec3(imageLoad(compactImg, ivec2(max(0, cell.x - 1), cell.y + yOff)).rgb);
                f16vec3 hcR1 = f16vec3(imageLoad(compactImg, ivec2(min(grid.x - 1, cell.x + 1), cell.y + yOff)).rgb);
                f16vec3 hcU1 = f16vec3(imageLoad(compactImg, ivec2(cell.x, max(0, cell.y - 1) + yOff)).rgb);
                f16vec3 hcD1 = f16vec3(imageLoad(compactImg, ivec2(cell.x, min(grid.y - 1, cell.y + 1) + yOff)).rgb);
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

    outColor = (pc.action == 7) ? vec4(relit, 1.0) : vec4(relit - base, 0.0);
}
