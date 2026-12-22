#version 450
layout(location = 0) out vec4 outColor;
layout(push_constant) uniform Params {
    uint iters;
    uint seed;
    uint width;
    uint height;
} pc;
void main() {
    vec2 xy = gl_FragCoord.xy;
    vec4 v = vec4(xy / float(pc.width), xy.yx / float(pc.width)) + float(pc.seed & 15u) * 0.001;
    for (uint i = 0u; i < pc.iters; ++i) {
        v = fract(fma(v, vec4(1.811), v.yzwx + 0.125));
        v = fract(fma(v.wxyz, vec4(1.373), v + 0.0625));
    }
    outColor = v;
}
