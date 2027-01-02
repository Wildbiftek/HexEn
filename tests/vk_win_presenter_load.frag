#version 450
layout(location = 0) out vec4 outColor;

layout(push_constant) uniform PC {
    uint frameId;
    uint loops;
    uint width;
    uint height;
} pc;

void main() {
    vec2 vUv = gl_FragCoord.xy / max(vec2(float(pc.width), float(pc.height)), vec2(1.0));
    // Configurable fullscreen ALU load (calibrates ~1.4 ms on Adreno X2-90 to match vk_apex_reconstruct).
    vec4 acc = vec4(vUv.x, vUv.y, float(pc.frameId & 255u) * (1.0 / 255.0), 1.0);
    for (uint i = 0u; i < pc.loops; ++i) {
        acc = fract(acc * vec4(1.013, 0.997, 1.029, 0.991) + vec4(0.11, 0.17, 0.23, 0.05));
        acc.xy = vec2(sin(acc.x * 6.2831853) * 0.5 + 0.5, cos(acc.y * 6.2831853) * 0.5 + 0.5);
    }
    // Deterministic per-frame verification pattern uniform across top/middle/bottom bands
    // so any torn or premature presentation mixes frameIds across scanout rows.
    float fR = float((pc.frameId * 37u + 17u) & 255u) * (1.0 / 255.0);
    float fG = float((pc.frameId * 73u + 53u) & 255u) * (1.0 / 255.0);
    float fB = float((pc.frameId * 113u + 89u) & 255u) * (1.0 / 255.0);
    // Tiny ALU dependence prevents dead-code elimination while keeping exact band encoding within 1/1024.
    float eps = (acc.x + acc.y) * 1e-4;
    vec3 col = vec3(fR, fG, fB) * 0.20 + vec3(eps);
    // Moving vertical fiducial stripe at x = (frameId * 19 % 256) / 256 for visual check.
    float barX = float((pc.frameId * 19u) & 255u) * (1.0 / 256.0);
    if (abs(vUv.x - barX) < 0.008) {
        col = vec3(0.40, 0.85, 0.30) + vec3(eps);
    }
    outColor = vec4(col, 1.0);
}
