#pragma once

#include "blur/Provider.hpp"
#include "../desktop/DesktopTypes.hpp"
#include "../helpers/math/Math.hpp"
#include "../helpers/memory/Memory.hpp"

#include <algorithm>
#include <optional>
#include <span>
#include <vector>

class CWLSurfaceResource;

namespace Render {
    struct SRenderModifData;
}

namespace Render::BlurPolicy {
    // Drop-shadow / frosted-glass padding around a blur_input_region layer's input rects.
    constexpr float INPUT_ROI_PAD_DEFAULT = 72.F;
    // Tight padding for key-color Liquid Glass layers whose shapes live strictly inside input rects.
    constexpr float                                  INPUT_ROI_PAD_LIQUID = 8.F;

    [[nodiscard]] constexpr std::optional<eBlurType> resolveVariant(std::optional<eBlurType> variant, bool liquid) noexcept {
        return variant ? variant : (liquid ? std::optional<eBlurType>{eBlurType::BLUR_LIQUID} : std::nullopt);
    }

    [[nodiscard]] constexpr float resolveStrength(float alpha, bool liquid, float blurMask, float blurStrength) noexcept {
        const float scale = (!liquid && blurMask > 0.F) ? blurMask : blurStrength;
        return alpha * std::clamp(scale, 0.F, 1.F);
    }

    [[nodiscard]] constexpr bool requiresLiveBlur(bool blockOptimization, bool liquid, bool useBlurShapes, float blurMask, std::optional<eBlurType> variant,
                                                  float blurStrength) noexcept {
        return blockOptimization || liquid || useBlurShapes || blurMask > 0.F || variant.has_value() || blurStrength < 0.999F;
    }

    [[nodiscard]] constexpr float inputRoiPad(bool liquid) noexcept {
        return liquid ? INPUT_ROI_PAD_LIQUID : INPUT_ROI_PAD_DEFAULT;
    }

    // Returns the active clientGeometryCrop() for a window's main surface, or full surface size otherwise.
    [[nodiscard]] CBox surfaceSourceBox(const SP<CWLSurfaceResource>& surface, const PHLWINDOW& window, bool mainSurface);

    // Resolves the main-surface owner window (if any) from a CWLSurfaceResource and returns surfaceSourceBox().
    [[nodiscard]] CBox surfaceSourceBox(const SP<CWLSurfaceResource>& surface);

    // Maps surface-local blur shapes from srcBox into dstBox (optionally applying renderModif),
    // appending transformed shapes into outShapes (if non-null, capped at MAX_BLUR_SHAPES) and
    // returning the 2px-padded union clipped to clipBounds (including smooth-union bridge when blended).
    [[nodiscard]] CRegion mapBlurShapes(std::span<const SBlurShape> srcShapes, const CBox& srcBox, const CBox& dstBox, const CBox& clipBounds, SRenderModifData* renderModif,
                                        std::vector<SBlurShape>* outShapes, Vector2D srcShapeBlend = {}, Vector2D* outShapeBlend = nullptr);

    // Computes the inverted opaque (non-opaque / transparent) region of surface mapped from srcBox into dstBox.
    // Returns an empty region if the entire srcBox is opaque.
    [[nodiscard]] CRegion inverseOpaqueRegion(const SP<CWLSurfaceResource>& surface, const CBox& srcBox, const CBox& dstBox);
}
