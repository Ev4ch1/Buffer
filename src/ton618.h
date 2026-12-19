// TON 618: Buffer's logo, drawn procedurally (no image resources). A pitch-black singularity with a razor
// photon ring, a tilted relativistic accretion disk (its near side crosses in front of the hole, Doppler-
// brightened on the approaching side), gravitational lensing arcs above and below, and a faint polar jet.
// Shared by the app (tray, window icons, Control Hub header, save popup) and tools\make_ton618_icon.cpp,
// which writes assets\ton618.ico for the exe's own icon. Header-only, no dependencies.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace ton618 {

struct Px { float r, g, b, a; };   // premultiplied

inline float Sat(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }
inline void Over(Px& d, float r, float g, float b, float a) {
    if (a <= 0) return;
    a = std::min(a, 1.0f);
    d.r = r * a + d.r * (1 - a);
    d.g = g * a + d.g * (1 - a);
    d.b = b * a + d.b * (1 - a);
    d.a = a + d.a * (1 - a);
}

// size x size straight-alpha BGRA (what icons and WIC want). accent = 0xRRGGBB tints the disk and glow;
// phase (radians) turns the disk's bright clumps, for the save popup's short accretion spin.
inline void Render(std::vector<uint32_t>& out, int size, uint32_t accent, float phase = 0.0f) {
    out.assign((size_t)size * size, 0);
    if (size <= 0) return;
    const float ar = ((accent >> 16) & 255) / 255.0f, ag = ((accent >> 8) & 255) / 255.0f, ab = (accent & 255) / 255.0f;
    const float R = size * 0.5f, px = 1.0f / R;          // one pixel in logo units (the logo spans -1..1)
    const int ss = size <= 48 ? 4 : size <= 128 ? 3 : 2;  // supersampling: crisp edges even at 16 x 16
    const bool tiny = size <= 24;
    const float holeR = 0.33f;
    const float ringW = std::max(px * 1.0f, 0.011f);              // photon ring: 1 px at icon sizes, a hairline when large
    const float lensR = holeR + std::max(px * 1.3f, 0.05f), lensW = std::max(px * 0.9f, 0.05f);
    const float tilt = -0.20f, cs = std::cos(tilt), sn = std::sin(tilt);
    const float da = 0.98f, db = std::max(0.25f, px * 1.9f);       // disk ellipse (thin, seen nearly edge-on)
    const float eIn = (holeR + std::max(px * 1.5f, 0.09f)) / da;   // inner edge just outside the hole
    const float jetW = std::max(px * 0.5f, 0.016f);
    auto mixw = [&](float t, float& r, float& g, float& b) { r = ar + (1 - ar) * t; g = ag + (1 - ag) * t; b = ab + (1 - ab) * t; };

    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            float sr = 0, sg = 0, sb = 0, sa = 0;
            for (int sy = 0; sy < ss; sy++) {
                for (int sx = 0; sx < ss; sx++) {
                    const float u = (x + (sx + 0.5f) / ss - R) / R, v = (y + (sy + 0.5f) / ss - R) / R;
                    const float r = std::sqrt(u * u + v * v);
                    if (r > 1.02f && std::fabs(u) > jetW * 4) continue;
                    Px c{};
                    // 1. soft accretion glow around the hole
                    if (r > holeR) Over(c, ar, ag, ab, (tiny ? 0.10f : 0.17f) * std::exp(-(r - holeR) / 0.17f));
                    // 2. polar jet: a hair-thin vertical beam fading away from the poles
                    {
                        const float av = std::fabs(v);
                        if (av > holeR * 0.9f && av < 1.0f) {
                            const float w = jetW * (1.0f + (av - holeR) * 1.6f);
                            const float fade = std::exp(-(av - holeR) * 2.6f) * Sat((av - holeR * 0.9f) / (holeR * 0.25f));
                            float jr, jg, jb;
                            mixw(0.65f, jr, jg, jb);
                            if (std::fabs(u) < w) Over(c, jr, jg, jb, (tiny ? 0.28f : 0.55f) * fade);
                            else if (std::fabs(u) < w * 4) Over(c, ar, ag, ab, 0.10f * fade);
                        }
                    }
                    // the disk, in its own tilted frame
                    const float du = u * cs - v * sn, dv = u * sn + v * cs;
                    const float ex = du / da, ey = dv / db, e = std::sqrt(ex * ex + ey * ey);
                    float dA = 0, dr = 0, dg = 0, dbl = 0;
                    if (e >= eIn && e <= 1.0f) {
                        const float t = (e - eIn) / (1.0f - eIn);
                        const float th = std::atan2(ey, ex);
                        const float dop = 0.55f - 0.45f * std::cos(th);            // approaching (left) side brighter
                        const float clumps = 0.86f + 0.14f * std::sin(5.0f * th + phase) * std::sin(3.0f * th - phase * 0.6f + 1.3f);
                        const float I = std::pow(1.0f - t, 1.35f);
                        const float hot = std::pow(1.0f - t, 3.0f) * dop;
                        mixw(0.18f + 0.72f * hot, dr, dg, dbl);
                        dA = Sat(I * dop * clumps * 1.35f) * Sat((1.0f - e) / 0.06f + 0.35f);
                    }
                    const bool front = dv > 0;
                    // 3. far side of the disk (mostly hidden behind the hole)
                    if (dA > 0 && !front) Over(c, dr, dg, dbl, dA);
                    // 4. lensing arcs: the far side bent over the top (bright) and under the bottom (fainter)
                    if (std::fabs(r - lensR) < lensW) {
                        const float k = r > 0 ? v / r : 0;
                        const float band = Sat(1.0f - std::fabs(r - lensR) / lensW);
                        const float a = band * band * (k < 0 ? 0.10f + 0.90f * std::pow(-k, 2.2f) : (tiny ? 0.0f : 0.06f + 0.50f * std::pow(k, 2.2f)));
                        float lr, lg, lb;
                        mixw(0.35f + 0.45f * a, lr, lg, lb);
                        Over(c, lr, lg, lb, a);
                    }
                    // 5. the singularity
                    if (r < holeR) Over(c, 5 / 255.0f, 6 / 255.0f, 8 / 255.0f, 1.0f);
                    // 6. razor photon ring on the event horizon
                    if (r >= holeR - ringW && r < holeR) {
                        float pr, pg, pb;
                        mixw(0.78f, pr, pg, pb);
                        Over(c, pr, pg, pb, 1.0f);
                    }
                    // 7. near side of the disk, crossing in front of the hole
                    if (dA > 0 && front) Over(c, dr, dg, dbl, r < holeR ? Sat(dA * 1.5f) : dA);
                    sr += c.r; sg += c.g; sb += c.b; sa += c.a;
                }
            }
            const float n = 1.0f / (ss * ss);
            sr *= n; sg *= n; sb *= n; sa *= n;
            if (sa <= 0.002f) continue;
            const uint32_t a8 = (uint32_t)std::lround(Sat(sa) * 255);
            const uint32_t r8 = (uint32_t)std::lround(Sat(sr / sa) * 255), g8 = (uint32_t)std::lround(Sat(sg / sa) * 255),
                           b8 = (uint32_t)std::lround(Sat(sb / sa) * 255);
            out[(size_t)y * size + x] = (a8 << 24) | (r8 << 16) | (g8 << 8) | b8;
        }
    }
}

}  // namespace ton618
