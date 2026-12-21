#pragma once
#include <algorithm>
#include <array>
#include <cmath>

namespace hexen::camera {
// Pixel centers are integers. Rays use +x right, +y down, +z forward.
// The proxy is a centered aspect fit. With horizontal FOV in degrees,
// map B -> A by K Rx(pitch) Ry(yaw) K^-1 (the inverse view transform).
struct Point {
    float x, y;
};
struct View {
    float cx, cy, f;
    static View fit(int w, int h, int source_w, int source_h, float degrees) {
        const float span = std::min(float(w), float(h) * source_w / source_h);
        return {(w - 1) * .5f, (h - 1) * .5f, .5f * span / std::tan(degrees * .00872664626f)};
    }
};
struct Rotation {
    View v{};
    float sy = 0, cy = 1, sp = 0, cp = 1;
    Rotation() = default;
    Rotation(View view, float yaw, float pitch)
        : v(view), sy(std::sin(yaw)), cy(std::cos(yaw)), sp(std::sin(pitch)), cp(std::cos(pitch)) {}
    Point source(float x, float y) const {
        const float u = x - v.cx, t = y - v.cy, z = cy * v.f - sy * u;
        const float depth = sp * t + cp * z;
        if (!(depth > .4f * v.f))
            return {-1000, -1000};
        const float scale = v.f / depth;
        return {v.cx + (cy * u + sy * v.f) * scale, v.cy + (cp * t - sp * z) * scale};
    }
};
struct Estimate {
    Rotation inverse;
    float gain = 0;
    bool accepted = false;
};
// No calibration is inferred or retained. Search around the observed pan,
// validate against translation AND identity on unseen points in all quadrants.
inline Estimate estimate(const float *a, const float *b, int w, int h, int sw, int sh, float fov, float dx,
                         float dy) {
    Estimate result;
    if (!a || !b || w < 96 || h < 96 || sw <= 0 || sh <= 0 || !(fov >= 50 && fov <= 115) ||
        !(dx * dx + dy * dy >= 4 && dx * dx + dy * dy <= 400))
        return result;
    auto v = View::fit(w, h, sw, sh, fov);
    int fw = std::min(w, (sw * h + sh / 2) / sh), fh = std::min(h, (sh * w + sw / 2) / sw);
    if (fw < 96 || fh < 96)
        return result;
    int x0 = (w - fw) / 2, y0 = (h - fh) / 2;
    struct Sample {
        int x, y, quadrant;
        float l;
    };
    std::array<Sample, 192> points{};
    int n = 0;
    auto luma = [](const float *p) { return (p[0] + 2 * p[1] + p[2]) * .25f; };
    for (int j = 0; j < 12; ++j)
        for (int i = 0; i < 16; ++i) {
            int x = x0 + 9 + (fw - 19) * i / 15 + (j * 3 + i) % 5,
                y = y0 + 9 + (fh - 19) * j / 11 + (i * 7 + j) % 5;
            auto ptr = b + 3 * (y * w + x);
            if (std::abs(luma(ptr - 3) - luma(ptr + 3)) + std::abs(luma(ptr - w * 3) - luma(ptr + w * 3)) <
                .03f)
                continue;
            points[n++] = {x, y, (i >= 8) + 2 * (j >= 6), luma(ptr)};
        }
    if (n < 80)
        return result;
    auto error = [&](const Sample &s, Point q) {
        if (!(q.x >= x0 && q.y >= y0 && q.x < x0 + fw - 1 && q.y < y0 + fh - 1))
            return .12f;
        int x = int(q.x), y = int(q.y);
        float u = q.x - x, t = q.y - y;
        auto p = a + 3 * (y * w + x);
        float top = (1 - u) * luma(p) + u * luma(p + 3);
        p += 3 * w;
        return std::min(.12f, std::abs(s.l - (1 - t) * top - t * ((1 - u) * luma(p) + u * luma(p + 3))));
    };
    float yaw = -std::atan(dx / v.f), pitch = std::atan(dy / v.f), best = 1e6f;
    // Disjoint fit / validation observations, no temporal leakage.
    for (float step : {1.6f, .8f, .4f, .2f, .1f}) {
        float y = yaw, p = pitch;
        for (int j = -1; j <= 1; ++j)
            for (int i = -1; i <= 1; ++i) {
                float yp = y + i * step / v.f, pp = p + j * step / v.f;
                if (std::abs(yp) > .15f || std::abs(pp) > .15f)
                    continue;
                Rotation candidate(v, yp, pp);
                float e = 0;
                for (int k = 0; k < n; k += 2)
                    e += error(points[k], candidate.source(points[k].x, points[k].y));
                if (e < best) {
                    best = e;
                    yaw = yp;
                    pitch = pp;
                }
            }
    }
    Rotation model(v, yaw, pitch);
    float fit[4]{}, pan[4]{}, identity = 0, sum = 0, control = 0;
    int support[4]{}, edge = 0, better = 0;
    for (int k = 1; k < n; k += 2) {
        auto s = points[k];
        int q = s.quadrant;
        auto pt = model.source(s.x, s.y);
        float r = error(s, pt), t = error(s, {s.x - dx, s.y - dy});
        fit[q] += r;
        pan[q] += t;
        sum += r;
        control += t;
        identity += error(s, {float(s.x), float(s.y)});
        if (r < .035f && r <= t + .005f)
            ++support[q];
        if (r + .005f < t) {
            ++better;
            if (std::abs(s.x - v.cx) > .33f * fw || std::abs(s.y - v.cy) > .33f * fh)
                ++edge;
        }
    }
    if (!(sum < .72f * control && sum < .65f * identity && sum < .016f * n) || better < n / 6 || edge < 9)
        return result;
    for (int i = 0; i < 4; i++)
        if (support[i] < 6 || fit[i] >= .93f * pan[i])
            return result;
    result.inverse = model;
    result.gain = 1 - sum / control;
    result.accepted = true;
    return result;
}
} // namespace hexen::camera
