#pragma once

#include <cstdint>
#include <cmath>
#include <algorithm>

namespace itk {

enum class ColormapId : int {
    Viridis = 0,
    Plasma = 1,
    Inferno = 2,
    Turbo = 3,
    CernBird = 4,
    COUNT = 5
};

inline const char* colormap_name(ColormapId id) {
    switch (id) {
        case ColormapId::Viridis:  return "Viridis";
        case ColormapId::Plasma:   return "Plasma";
        case ColormapId::Inferno:  return "Inferno";
        case ColormapId::Turbo:    return "Turbo";
        case ColormapId::CernBird: return "CERN Bird";
        default:                   return "Viridis";
    }
}

struct RGBStop {
    float t;
    uint8_t r, g, b;
};

struct ColormapLUT {
    uint32_t rgba[256]; // Packed R | (G<<8) | (B<<16) | (A<<24) for DX11 R8G8B8A8_UNORM

    static uint32_t pack_rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
        return static_cast<uint32_t>(r) |
               (static_cast<uint32_t>(g) << 8) |
               (static_cast<uint32_t>(b) << 16) |
               (static_cast<uint32_t>(a) << 24);
    }

    static ColormapLUT build(const RGBStop* stops, int n_stops) {
        ColormapLUT lut{};
        for (int i = 0; i < 256; ++i) {
            float t = static_cast<float>(i) / 255.0f;
            int s = 0;
            while (s + 1 < n_stops && stops[s + 1].t < t) ++s;
            if (s + 1 >= n_stops) {
                lut.rgba[i] = pack_rgba(stops[n_stops - 1].r, stops[n_stops - 1].g, stops[n_stops - 1].b);
            } else {
                float span = stops[s + 1].t - stops[s].t;
                float u = (span > 1e-6f) ? ((t - stops[s].t) / span) : 0.0f;
                u = (std::max)(0.0f, (std::min)(1.0f, u));
                uint8_t r = static_cast<uint8_t>(stops[s].r + u * (stops[s + 1].r - stops[s].r) + 0.5f);
                uint8_t g = static_cast<uint8_t>(stops[s].g + u * (stops[s + 1].g - stops[s].g) + 0.5f);
                uint8_t b = static_cast<uint8_t>(stops[s].b + u * (stops[s + 1].b - stops[s].b) + 0.5f);
                lut.rgba[i] = pack_rgba(r, g, b);
            }
        }
        return lut;
    }
};

inline const ColormapLUT& get_colormap_lut(ColormapId id) {
    static const RGBStop kViridis[] = {
        {0.00f,  68,   1,  84}, {0.15f,  72,  40, 120}, {0.30f,  62,  74, 137},
        {0.45f,  49, 104, 142}, {0.60f,  38, 130, 142}, {0.75f,  53, 183, 121},
        {0.90f, 180, 222,  44}, {1.00f, 253, 231,  37}
    };
    static const RGBStop kPlasma[] = {
        {0.00f,  13,   8, 135}, {0.18f,  84,   2, 163}, {0.35f, 139,  10, 165},
        {0.52f, 185,  50, 137}, {0.68f, 219,  92, 104}, {0.84f, 244, 136,  73},
        {1.00f, 240, 249,  33}
    };
    static const RGBStop kInferno[] = {
        {0.00f,   0,   0,   4}, {0.18f,  40,  11,  84}, {0.36f, 101,  21, 110},
        {0.54f, 159,  42,  99}, {0.72f, 212,  72,  66}, {0.86f, 245, 125,  21},
        {1.00f, 252, 255, 164}
    };
    static const RGBStop kTurbo[] = {
        {0.00f,  48,  18,  59}, {0.16f,  70, 107, 227}, {0.33f,  40, 188, 235},
        {0.50f,  50, 242, 152}, {0.66f, 164, 252,  60}, {0.82f, 238, 207,  58},
        {0.92f, 251, 126,  33}, {1.00f, 122,   4,   3}
    };
    static const RGBStop kCernBird[] = {
        {0.00f,  53,  42, 135}, {0.16f,  15,  92, 221}, {0.33f,  20, 129, 214},
        {0.50f,   6, 164, 202}, {0.66f,  46, 183, 164}, {0.80f, 135, 191, 119},
        {0.92f, 209, 187,  89}, {1.00f, 249, 251,  14}
    };

    static const ColormapLUT luts[5] = {
        ColormapLUT::build(kViridis, 8),
        ColormapLUT::build(kPlasma, 7),
        ColormapLUT::build(kInferno, 7),
        ColormapLUT::build(kTurbo, 8),
        ColormapLUT::build(kCernBird, 8),
    };
    int idx = static_cast<int>(id);
    if (idx < 0 || idx >= 5) idx = 0;
    return luts[idx];
}

} // namespace itk
