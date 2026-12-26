#include "BlurPolicy.hpp"

#include "types.hpp"
#include "../desktop/view/WLSurface.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../protocols/core/Compositor.hpp"

#include <cmath>

using namespace Render;

CBox Render::BlurPolicy::surfaceSourceBox(const SP<CWLSurfaceResource>& surface, const PHLWINDOW& window, bool mainSurface) {
    if (!surface)
        return {};

    CBox srcBox = {{}, surface->m_current.size};
    if (mainSurface && window) {
        if (const auto CROP = window->clientGeometryCrop(); CROP && CROP->width > 0.0 && CROP->height > 0.0)
            srcBox = *CROP;
    }
    return srcBox;
}

CBox Render::BlurPolicy::surfaceSourceBox(const SP<CWLSurfaceResource>& surface) {
    if (!surface)
        return {};

    PHLWINDOW ownerWindow;
    bool      isMainSurface = false;
    if (const auto WLSURF = Desktop::View::CWLSurface::fromResource(surface)) {
        if (const auto WIN = Desktop::View::CWindow::fromView(WLSURF->view()); WIN && WIN->wlSurface() && WIN->wlSurface()->resource() == surface) {
            ownerWindow   = WIN;
            isMainSurface = true;
        }
    }
    return surfaceSourceBox(surface, ownerWindow, isMainSurface);
}

CRegion Render::BlurPolicy::mapBlurShapes(std::span<const SBlurShape> srcShapes, const CBox& srcBox, const CBox& dstBox, const CBox& clipBounds, SRenderModifData* renderModif,
                                          std::vector<SBlurShape>* outShapes, Vector2D srcShapeBlend, Vector2D* outShapeBlend) {
    CRegion region;
    if (outShapeBlend)
        *outShapeBlend = {};
    if (srcShapes.empty() || srcBox.width <= 0.0 || srcBox.height <= 0.0 || dstBox.width <= 0.0 || dstBox.height <= 0.0)
        return region;

    const double   sx         = dstBox.width / srcBox.width;
    const double   sy         = dstBox.height / srcBox.height;
    const double   sr         = 0.5 * (sx + sy);
    const float    ms         = renderModif ? renderModif->combinedScale() : 1.F;
    const size_t   n          = std::min(srcShapes.size(), MAX_BLUR_SHAPES);
    const double   blendScale = sr * sc<double>(ms);
    const Vector2D scaledBlend{std::max(0.0, srcShapeBlend.x * blendScale), std::max(0.0, srcShapeBlend.y * blendScale)};
    if (outShapeBlend)
        *outShapeBlend = scaledBlend;

    if (outShapes)
        outShapes->reserve(outShapes->size() + n);

    bool   hasFirst = false;
    CBox   firstBox;
    double unionMinX = 0.0;
    double unionMaxX = 0.0;

    for (size_t i = 0; i < n; ++i) {
        const auto& sh = srcShapes[i];
        CBox        b{
            dstBox.x + (sh.box.x - srcBox.x) * sx,
            dstBox.y + (sh.box.y - srcBox.y) * sy,
            sh.box.width * sx,
            sh.box.height * sy,
        };
        if (renderModif)
            renderModif->applyToBox(b);
        if (b.width < 1.0 || b.height < 1.0)
            continue;

        if (!hasFirst) {
            firstBox  = b;
            unionMinX = b.x;
            unionMaxX = b.x + b.width;
            hasFirst  = true;
        } else {
            unionMinX = std::min(unionMinX, b.x);
            unionMaxX = std::max(unionMaxX, b.x + b.width);
        }

        if (outShapes) {
            outShapes->push_back(SBlurShape{
                .box           = b,
                .radius        = sh.radius * sc<float>(sr * ms),
                .roundingPower = sh.roundingPower,
                .alpha         = sh.alpha,
            });
        }

        CBox padded = b.copy().expand(2.0).intersection(clipBounds);
        if (padded.width >= 1.0 && padded.height >= 1.0)
            region.add(padded);
    }

    if (hasFirst && (scaledBlend.x > 1e-4 || scaledBlend.y > 1e-4) && unionMaxX > unionMinX) {
        // Cover the horizontal smooth-union bridge between metaball shapes within shape 0's row band.
        CBox bridge = CBox{unionMinX, firstBox.y, unionMaxX - unionMinX, firstBox.height}.expand(2.0).intersection(clipBounds);
        if (bridge.width >= 1.0 && bridge.height >= 1.0)
            region.add(bridge);
    }

    return region;
}

CRegion Render::BlurPolicy::inverseOpaqueRegion(const SP<CWLSurfaceResource>& surface, const CBox& srcBox, const CBox& dstBox) {
    if (!surface || srcBox.width <= 0.0 || srcBox.height <= 0.0 || dstBox.width <= 0.0 || dstBox.height <= 0.0)
        return {};

    pixman_box32_t pb = {
        sc<int>(std::floor(srcBox.x)),
        sc<int>(std::floor(srcBox.y)),
        sc<int>(std::ceil(srcBox.x + srcBox.width)),
        sc<int>(std::ceil(srcBox.y + srcBox.height)),
    };
    CRegion inv = surface->m_current.opaque;
    inv.invert(&pb).intersect(srcBox);
    if (inv.empty())
        return {};

    if (srcBox.x != 0.0 || srcBox.y != 0.0)
        inv.translate(-srcBox.pos());
    inv.scale({dstBox.width / srcBox.width, dstBox.height / srcBox.height});
    return inv;
}
