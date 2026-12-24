#pragma once

#include "../../desktop/DesktopTypes.hpp"

#include <cstdint>
#include <vector>

namespace Render::GL::SelfFramedProbe {

    enum class eSelfFramedVerdict : uint8_t {
        INCONCLUSIVE = 0,
        EDGE_TO_EDGE = 1,
        RECT_INSET   = 2,
        SHAPED       = 3,
    };

    struct SBoxInsets {
        double left   = 0.0;
        double top    = 0.0;
        double right  = 0.0;
        double bottom = 0.0;

        bool   empty() const {
            return left <= 0.0 && top <= 0.0 && right <= 0.0 && bottom <= 0.0;
        }

        bool operator==(const SBoxInsets& o) const = default;
    };

    struct SProbeResult {
        eSelfFramedVerdict verdict = eSelfFramedVerdict::INCONCLUSIVE;
        SBoxInsets         insetsPx;
    };

    struct SScanStrips {
        uint8_t              topEdgeMaxAlpha    = 0;
        uint8_t              bottomEdgeMaxAlpha = 0;
        uint8_t              leftEdgeMaxAlpha   = 0;
        uint8_t              rightEdgeMaxAlpha  = 0;
        std::vector<uint8_t> hScan1;
        std::vector<uint8_t> hScan2;
        std::vector<uint8_t> vScan1;
        std::vector<uint8_t> vScan2;
    };

    constexpr uint8_t EDGE_TRANSPARENT_MAX_ALPHA = 20;
    constexpr uint8_t INTERIOR_VISIBLE_MIN_ALPHA = 40;
    constexpr uint8_t CONTENT_EDGE_MIN_ALPHA     = 128;

    SProbeResult      analyzeStrips(const SScanStrips& strips);
    bool              shouldApplyShapedVerdict(bool isFloating, uint8_t consecutiveShapedHits);

    // Async PBO probe for CSD windows with client-drawn transparent margins.
    // Call with an active GL context during main-surface rendering.
    void update(const PHLWINDOW& window);
    void cleanup();

}
