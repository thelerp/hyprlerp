#include "OcclusionCull.hpp"

#include "../desktop/state/WindowState.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../desktop/view/window/WindowEffectsController.hpp"
#include "../desktop/view/window/WindowPresentation.hpp"
#include "../fullscreen/FullscreenController.hpp"
#include "../overview/MissionControl.hpp"
#include "../output/Monitor.hpp"
#include "../workspace/HLWorkspace.hpp"
#include "decorations/titlebar/TitleBar.hpp"

#include <cmath>

using namespace Desktop::View;

namespace {
    bool isWorkspaceFullscreenWindow(const PHLWINDOW& w) {
        return Fullscreen::controller() && Fullscreen::controller()->isFullscreen(w) &&
            !(w->isFloating() && Fullscreen::controller()->isFullscreen(w, Fullscreen::FSMODE_MAXIMIZED));
    }
}

void Render::subtractRoundedCorners(CRegion& region, const CBox& box, const Math::SCornerRadii& physRadii, double scale, double aaMargin) {
    if (region.empty() || !physRadii.isRounded())
        return;

    const double invScale = scale > 0.0 ? (1.0 / scale) : 1.0;
    const auto   padR     = [&](float r) -> double {
        if (r <= 0.F)
            return 0.0;
        return std::ceil((sc<double>(r) + aaMargin) * invScale);
    };

    const double tl = padR(physRadii.topLeft);
    const double tr = padR(physRadii.topRight);
    const double br = padR(physRadii.bottomRight);
    const double bl = padR(physRadii.bottomLeft);

    const double x0 = std::floor(box.x);
    const double y0 = std::floor(box.y);
    const double x1 = std::ceil(box.x + box.w);
    const double y1 = std::ceil(box.y + box.h);

    if (tl > 0.0)
        region.subtract(CBox{x0, y0, tl, tl});
    if (tr > 0.0)
        region.subtract(CBox{x1 - tr, y0, tr, tr});
    if (br > 0.0)
        region.subtract(CBox{x1 - br, y1 - br, br, br});
    if (bl > 0.0)
        region.subtract(CBox{x0, y1 - bl, bl, bl});
}

void Render::cullOccludedWindowDamage(const PHLWINDOW& owner, const PHLMONITOR& m, CRegion& pixelDamage) {
    if (pixelDamage.empty() || !owner || !m || !owner->mapped() || (owner->m_state & WINDOW_STATE_PINNED))
        return;
    if (m->needsACopyFB() || m->needsUnmodifiedCopy() || m->m_activeSpecialWorkspace)
        return;
    if (g_pMissionControl && g_pMissionControl->shouldRender(m))
        return;

    const auto ws = owner->presentation().workspace();
    if (!ws || ws->m_alpha->value() < 1.F)
        return;

    const bool wsSliding = ws->m_renderOffset->isBeingAnimated();
    if (ws != m->m_activeWorkspace && !wsSliding)
        return;

    const Vector2D wsOffset = wsSliding ? ws->m_renderOffset->value() : Vector2D{};

    const bool     ownerFloating = owner->isFloating();
    const bool     ownerWsFs     = isWorkspaceFullscreenWindow(owner);
    const auto&    windows       = Desktop::windowState()->windows();

    bool           seenOwner = false;
    for (const auto& above : windows) {
        if (above == owner) {
            seenOwner = true;
            continue;
        }
        if (!above || !above->mapped() || above->isHidden())
            continue;
        if (above->presentation().workspace() != ws)
            continue;

        const bool aboveWsFs = isWorkspaceFullscreenWindow(above);
        const bool isAbove =
            (aboveWsFs && !ownerWsFs && !(ownerFloating && owner->shouldRenderOverFullscreen())) || (!aboveWsFs && above->isFloating() && (!ownerFloating || seenOwner));
        if (!isAbove)
            continue;

        if (above->positionAnimation()->isBeingAnimated() || above->sizeAnimation()->isBeingAnimated() || above->sizeChangeAnimationActive() ||
            above->effects().hasActiveTransformers())
            continue;

        auto& pres = above->presentation();
        if (pres.alphaValue(WINDOW_ALPHA_FADE) < 1.F || pres.alphaValue(WINDOW_ALPHA_FULLSCREEN) < 1.F || pres.alphaValue(WINDOW_ALPHA_ACTIVE) < 1.F)
            continue;
        if (!pres.opaque() && !above->m_ruleApplicator->RGBX().valueOrDefault())
            continue;

        CBox               aboveBox     = above->getWindowMainSurfaceBox();
        Math::SCornerRadii logicalRadii = pres.surfaceRounding();
        TitleBarDecor::CTitleBar::expandOpaqueCutout(above, 1.F, aboveBox, logicalRadii);
        aboveBox.translate(wsOffset - m->m_position).scale(m->m_scale).round();
        if (wsSliding)
            aboveBox.expand(-1.0);
        if (aboveBox.empty())
            continue;

        CRegion    opaqueAbove{aboveBox};
        const auto r = (logicalRadii * m->m_scale).clamped(aboveBox.size());
        subtractRoundedCorners(opaqueAbove, aboveBox, r);

        pixelDamage.subtract(opaqueAbove);
        if (pixelDamage.empty())
            return;
    }
}
