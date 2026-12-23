#pragma once

#include "../config/shared/complex/ComplexDataTypes.hpp"
#include "../helpers/Color.hpp"
#include "../helpers/math/CornerRadii.hpp"
#include "decorations/AnimatedDecorationGradient.hpp"

#include <cstdint>
#include <cstring>
#include <string_view>
#include <hyprutils/math/Box.hpp>

namespace Render::BackdropHash {
    inline constexpr uint64_t SEED = 1469598103934665603ULL;

    inline void               mix(uint64_t& h, uint64_t v) {
        h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    }

    inline void mixFloat(uint64_t& h, float f) {
        uint32_t bits = 0;
        std::memcpy(&bits, &f, sizeof(bits));
        mix(h, bits);
    }

    inline void mixDouble(uint64_t& h, double d) {
        uint64_t bits = 0;
        std::memcpy(&bits, &d, sizeof(bits));
        mix(h, bits);
    }

    inline void mixString(uint64_t& h, std::string_view s) {
        mix(h, sc<uint64_t>(s.size()));
        uint64_t acc = 1469598103934665603ULL;
        for (const unsigned char c : s) {
            acc ^= c;
            acc *= 1099511628211ULL;
        }
        mix(h, acc);
    }

    inline void mixBox(uint64_t& h, const Hyprutils::Math::CBox& b) {
        mixDouble(h, b.x);
        mixDouble(h, b.y);
        mixDouble(h, b.width);
        mixDouble(h, b.height);
    }

    inline void mixRadii(uint64_t& h, const Math::SCornerRadii& r) {
        mixFloat(h, r.topLeft);
        mixFloat(h, r.topRight);
        mixFloat(h, r.bottomRight);
        mixFloat(h, r.bottomLeft);
    }

    inline void mixColor(uint64_t& h, const CHyprColor& c) {
        mixDouble(h, c.r);
        mixDouble(h, c.g);
        mixDouble(h, c.b);
        mixDouble(h, c.a);
    }

    inline void mixGradient(uint64_t& h, const Config::CGradientValueData& g) {
        mix(h, g.m_colors.size());
        mixFloat(h, g.m_angle);
        for (const auto& c : g.m_colors)
            mixColor(h, c);
    }

    inline void mixAnimatedGradient(uint64_t& h, const CAnimatedDecorationGradient::SRenderState& g) {
        mixGradient(h, g.current);
        if (g.transitioning) {
            mix(h, 1ULL);
            mixFloat(h, g.progress);
            mixGradient(h, g.previous);
        }
    }
}
