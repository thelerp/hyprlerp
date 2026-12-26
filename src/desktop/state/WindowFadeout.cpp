#include "WindowFadeout.hpp"
#include "FadingOutState.hpp"
#include "WindowState.hpp"
#include "../view/window/Window.hpp"
#include "../view/window/WindowPresentation.hpp"
#include "../../workspace/HLWorkspace.hpp"
#include "../../config/ConfigValue.hpp"
#include "../../config/shared/animation/AnimationTree.hpp"
#include "../../animation/AnimationManager.hpp"
#include "../../fullscreen/FullscreenController.hpp"
#include "../../output/Monitor.hpp"
#include "../../output/MonitorWindowTransaction.hpp"
#include "../../render/Framebuffer.hpp"
#include "../../output/Damage.hpp"
#include "../../render/Renderer.hpp"
#include "../../render/decorations/DecorationPositioner.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

using namespace Desktop;
using namespace Desktop::View;

static int windowZIndex(PHLWINDOW window) {
    const auto& WINDOWS = windowState()->windows();
    const auto  IT      = std::ranges::find(WINDOWS, window);
    return IT == WINDOWS.end() ? 0 : std::distance(WINDOWS.begin(), IT);
}

static bool shouldBlurWindow(PHLWINDOW window) {
    static auto PBLUR = CConfigValue<Config::BOOL>("decoration:blur:enabled");
    if (!*PBLUR)
        return false;

    if (window->m_ruleApplicator->noBlur().valueOrDefault() || window->m_ruleApplicator->RGBX().valueOrDefault() || window->presentation().opaque())
        return false;

    auto surface = window->wlSurface();
    if (surface && surface->m_hasBackgroundEffect)
        return !surface->m_blurRegion.empty();

    return true;
}

static void damageFadeoutMonitor(PHLMONITORREF monitor) {
    if (const auto MONITOR = monitor.lock(); MONITOR)
        Monitor::Damage::monitor(MONITOR);
}

SP<CWindowFadeout> CWindowFadeout::createBase(PHLWINDOW window, SP<Render::IFramebuffer> snapshot, SP<Render::IFramebuffer> workspaceSnapshot, std::optional<CBox> sourceBox) {
    static auto PBLURXRAY  = CConfigValue<Config::BOOL>("decoration:blur:xray");
    static auto PDIMAROUND = CConfigValue<Config::FLOAT>("decoration:dim_around");

    if (!window || (!snapshot && !workspaceSnapshot))
        return nullptr;

    const auto MONITOR = window->m_monitor.lock();
    if (!MONITOR)
        return nullptr;

    const auto SNAPSHOT_BOX         = sourceBox.value_or(window->geometricBox(Desktop::View::IGeometric::GEOMETRIC_CURRENT));
    auto       fadeout              = SP<CWindowFadeout>(new CWindowFadeout());
    fadeout->m_monitor              = MONITOR;
    fadeout->m_workspace            = window->m_workspace;
    fadeout->m_framebuffer          = snapshot;
    fadeout->m_workspaceFramebuffer = workspaceSnapshot;
    fadeout->m_zIndex               = windowZIndex(window);
    fadeout->m_sourcePos            = SNAPSHOT_BOX.pos() - MONITOR->m_position;
    fadeout->m_sourceSize           = SNAPSHOT_BOX.size();
    fadeout->m_source               = {
        .type          = eFadeoutSource::WINDOW,
        .workspace     = window->m_workspace,
        .pinned        = window->isFloating() && (window->m_state & WINDOW_STATE_PINNED),
        .noScreenShare = window->m_ruleApplicator->noScreenShare().valueOrDefault(),
    };
    const bool OVERFULLSCREEN =
        window->isFloating() && window->shouldRenderOverFullscreen() && window->m_workspace && Fullscreen::controller()->hasFullscreen(window->m_workspace, true);
    fadeout->m_plane         = !window->isFloating() ? FADEOUT_PLANE_WINDOW_TILED : (OVERFULLSCREEN ? FADEOUT_PLANE_WINDOW_OVER_FULLSCREEN : FADEOUT_PLANE_WINDOW_FLOATING);
    fadeout->m_rounding      = window->presentation().surfaceRounding();
    fadeout->m_roundingPower = window->presentation().roundingPower();
    fadeout->m_blur          = shouldBlurWindow(window);
    fadeout->m_blurXray      = window->m_ruleApplicator->xray().valueOr(*PBLURXRAY != 0);

    const auto FULL_EXTENTS  = Render::decorationPositioner() ? window->getFullWindowExtents() : SBoxExtents{{16.0, 16.0}, {16.0, 16.0}};
    fadeout->m_damageExtents = {
        .topLeft     = {std::ceil(std::max(0.0, FULL_EXTENTS.topLeft.x)) + 4.0, std::ceil(std::max(0.0, FULL_EXTENTS.topLeft.y)) + 4.0},
        .bottomRight = {std::ceil(std::max(0.0, FULL_EXTENTS.bottomRight.x)) + 4.0, std::ceil(std::max(0.0, FULL_EXTENTS.bottomRight.y)) + 4.0},
    };
    if (const auto FB = fadeout->m_framebuffer ? fadeout->m_framebuffer : fadeout->m_workspaceFramebuffer;
        FB && FB->m_snapshotLogicalBox && FB->m_snapshotLogicalBox->w > 0.0 && FB->m_snapshotLogicalBox->h > 0.0) {
        const CBox& SNAP = *FB->m_snapshotLogicalBox;
        fadeout->m_damageExtents.addExtents({
            .topLeft     = {std::ceil(std::max(0.0, fadeout->m_sourcePos.x - SNAP.x)) + 2.0, std::ceil(std::max(0.0, fadeout->m_sourcePos.y - SNAP.y)) + 2.0},
            .bottomRight = {std::ceil(std::max(0.0, (SNAP.x + SNAP.w) - (fadeout->m_sourcePos.x + fadeout->m_sourceSize.x))) + 2.0,
                            std::ceil(std::max(0.0, (SNAP.y + SNAP.h) - (fadeout->m_sourcePos.y + fadeout->m_sourceSize.y))) + 2.0},
        });
    }

    if (*PDIMAROUND && window->m_ruleApplicator->dimAround().valueOrDefault())
        fadeout->m_effects.dimAroundAlpha = *PDIMAROUND;

    return fadeout;
}

void CWindowFadeout::damageFadeoutBox() {
    if (m_effects.dimAroundAlpha > 0.F) {
        damageFadeoutMonitor(m_monitor);
        return;
    }

    const CBox BASE = currentBox();
    CBox       curr = BASE;
    if (m_sourceSize.x > 0.0 && m_sourceSize.y > 0.0) {
        const double scaleX = std::max(1.0, curr.w / m_sourceSize.x);
        const double scaleY = std::max(1.0, curr.h / m_sourceSize.y);
        curr.addExtents({
            .topLeft     = {m_damageExtents.topLeft.x * scaleX, m_damageExtents.topLeft.y * scaleY},
            .bottomRight = {m_damageExtents.bottomRight.x * scaleX, m_damageExtents.bottomRight.y * scaleY},
        });

        const auto FB = m_framebuffer ? m_framebuffer : m_workspaceFramebuffer;
        if (FB && FB->m_snapshotLogicalBox && FB->m_snapshotLogicalBox->w > 0.0 && FB->m_snapshotLogicalBox->h > 0.0) {
            const CBox&    SNAP  = *FB->m_snapshotLogicalBox;
            const Vector2D SCALE = {BASE.w / m_sourceSize.x, BASE.h / m_sourceSize.y};
            CBox           snapBox{
                BASE.x - ((m_sourcePos.x - SNAP.x) * SCALE.x),
                BASE.y - ((m_sourcePos.y - SNAP.y) * SCALE.y),
                SNAP.w * SCALE.x,
                SNAP.h * SCALE.y,
            };
            snapBox.expand(2.0);
            curr = unionBoxes(curr, snapBox);
        }
    } else {
        curr.addExtents(m_damageExtents);
    }

    const CBox box  = m_lastDamageBox ? unionBoxes(*m_lastDamageBox, curr) : curr;
    m_lastDamageBox = curr;
    Monitor::Damage::box(box);
}

static void attachFadeoutDamageCallbacks(const SP<CWindowFadeout>& fadeout, PHLANIMVAR<Vector2D>& pos, PHLANIMVAR<Vector2D>& size, PHLANIMVAR<float>& alpha) {
    const WP<CWindowFadeout> WEAK = fadeout;
    const auto               cb   = [WEAK](auto) {
        if (const auto FADEOUT = WEAK.lock())
            FADEOUT->damageFadeoutBox();
    };
    pos->setUpdateCallback(cb);
    size->setUpdateCallback(cb);
    alpha->setUpdateCallback(cb);
}

SP<CWindowFadeout> CWindowFadeout::create(PHLWINDOW window, SP<Render::IFramebuffer> snapshot, float sourceAlpha, SP<Render::IFramebuffer> workspaceSnapshot) {
    auto fadeout = createBase(window, std::move(snapshot), std::move(workspaceSnapshot));
    if (!fadeout)
        return nullptr;

    const auto MONITOR        = fadeout->m_monitor.lock();
    const auto ANIMCTX        = window->presentation().animateOut();
    fadeout->m_animationGoal  = CBox{ANIMCTX.pos.to, ANIMCTX.size.to};
    fadeout->m_noAnim         = window->m_ruleApplicator->noAnim().valueOrDefault();
    fadeout->m_noGeometryAnim = window->backend().traits().suggestsNoBorder;

    Animation::mgr()->createAnimation(window->position(IGeometric::GEOMETRIC_CURRENT), fadeout->m_realPosition, Config::animationTree()->getAnimationPropertyConfig("windowsOut"),
                                      AVARDAMAGE_NONE);
    Animation::mgr()->createAnimation(window->size(IGeometric::GEOMETRIC_CURRENT), fadeout->m_realSize, Config::animationTree()->getAnimationPropertyConfig("windowsOut"),
                                      AVARDAMAGE_NONE);
    Animation::mgr()->createAnimation(sourceAlpha, fadeout->m_alpha, Config::animationTree()->getAnimationPropertyConfig("fadeOut"), AVARDAMAGE_NONE);

    attachFadeoutDamageCallbacks(fadeout, fadeout->m_realPosition, fadeout->m_realSize, fadeout->m_alpha);

    if (!window->isFloating() && MONITOR->m_windowTransaction && MONITOR->m_windowTransaction->holdClosingWindow(fadeout))
        return fadeout;

    fadeout->startAnimation();

    return fadeout;
}

SP<CWindowFadeout> CWindowFadeout::createForMinimize(PHLWINDOW window, SP<Render::IFramebuffer> snapshot, float sourceAlpha, const CBox& sourceBox, const CBox& targetBox) {
    auto fadeout = createBase(window, std::move(snapshot), nullptr, sourceBox);
    if (!fadeout)
        return nullptr;

    const auto MINIMIZE_CFG = Config::animationTree()->getAnimationPropertyConfig("windowsMinimize");

    Animation::mgr()->createAnimation(sourceBox.pos(), fadeout->m_realPosition, MINIMIZE_CFG, AVARDAMAGE_NONE);
    Animation::mgr()->createAnimation(sourceBox.size(), fadeout->m_realSize, MINIMIZE_CFG, AVARDAMAGE_NONE);
    Animation::mgr()->createAnimation(sourceAlpha, fadeout->m_alpha, MINIMIZE_CFG, AVARDAMAGE_NONE);

    attachFadeoutDamageCallbacks(fadeout, fadeout->m_realPosition, fadeout->m_realSize, fadeout->m_alpha);

    fadeout->m_realPosition->setValueAndWarp(sourceBox.pos());
    fadeout->m_realSize->setValueAndWarp(sourceBox.size());
    fadeout->m_alpha->setValueAndWarp(sourceAlpha);

    *fadeout->m_realPosition = targetBox.pos();
    *fadeout->m_realSize     = targetBox.size();
    *fadeout->m_alpha        = 0.F;

    return fadeout;
}

SP<CWindowFadeout> CWindowFadeout::createForSizeChange(PHLWINDOW window, SP<Render::IFramebuffer> snapshot, const CBox& sourceBox) {
    auto fadeout = createBase(window, std::move(snapshot), nullptr, sourceBox);
    if (!fadeout)
        return nullptr;

    fadeout->m_window = window;
    // The live window stays visible underneath during size changes and handles its own blur.
    fadeout->m_blur = false;
    if (window->isFloating() && Fullscreen::controller()->isFullscreen(window) && !Fullscreen::controller()->isFullscreen(window, Fullscreen::FSMODE_MAXIMIZED))
        fadeout->m_plane = FADEOUT_PLANE_WINDOW_FLOATING;

    const auto MOVE_CFG = Config::animationTree()->getAnimationPropertyConfig("windowsMove");

    Animation::mgr()->createAnimation(1.F, fadeout->m_alpha, MOVE_CFG, AVARDAMAGE_NONE);

    const WP<CWindowFadeout> WEAK = fadeout;
    fadeout->m_alpha->setUpdateCallback([WEAK](auto) {
        if (const auto FADEOUT = WEAK.lock()) {
            if (const auto WIN = FADEOUT->followedWindow(); WIN && Render::decorationPositioner())
                Monitor::Damage::window(WIN);
            else
                damageFadeoutMonitor(FADEOUT->monitor());
        }
    });

    fadeout->m_alpha->setValueAndWarp(1.F);

    return fadeout;
}

void CWindowFadeout::startSizeChange() {
    if (m_cancelled || !m_alpha)
        return;

    *m_alpha = 0.F;
}

void CWindowFadeout::cancel() {
    if (m_cancelled)
        return;

    m_cancelled = true;
    damageFadeoutBox();
    m_window.reset();

    if (m_alpha) {
        m_alpha->resetAllCallbacks();
        m_alpha->setValueAndWarp(0.F);
    }

    if (m_realPosition) {
        m_realPosition->resetAllCallbacks();
        m_realPosition->setValueAndWarp(m_realPosition->value());
    }

    if (m_realSize) {
        m_realSize->resetAllCallbacks();
        m_realSize->setValueAndWarp(m_realSize->value());
    }

    if (fadingOutState())
        fadingOutState()->remove(this);
}

void CWindowFadeout::startAnimation() {
    const auto GOAL = std::exchange(m_animationGoal, std::nullopt);
    if (!GOAL)
        return;

    *m_realPosition = GOAL->pos();
    *m_realSize     = GOAL->size();
    *m_alpha        = 0.F;

    // Publication happens after the animation tick: disabled channels must not
    // leave the old snapshot over the replacement geometry for another frame.
    static auto PANIMATIONS = CConfigValue<Config::INTEGER>("animations:enabled");
    if (m_noAnim || !*PANIMATIONS || m_noGeometryAnim || !m_realPosition->enabled())
        m_realPosition->warp();
    if (m_noAnim || !*PANIMATIONS || m_noGeometryAnim || !m_realSize->enabled())
        m_realSize->warp();
    if (m_noAnim || !*PANIMATIONS || !m_alpha->enabled())
        m_alpha->warp();
    damageFadeoutBox();
}

void CWindowFadeout::discard() {
    m_animationGoal.reset();
    if (m_alpha)
        m_alpha->setValueAndWarp(0.F);
    if (m_realPosition)
        m_realPosition->warp();
    if (m_realSize)
        m_realSize->warp();
    damageFadeoutBox();
}

PHLMONITORREF CWindowFadeout::monitor() const {
    return m_monitor;
}

eFadeoutPlane CWindowFadeout::plane() const {
    return m_plane;
}

int CWindowFadeout::zIndex() const {
    return m_zIndex;
}

CBox CWindowFadeout::currentBox() const {
    if (const auto WINDOW = m_window.lock())
        return WINDOW->geometricBox(Desktop::View::IGeometric::GEOMETRIC_CURRENT);

    if (m_realPosition && m_realSize)
        return {m_realPosition->value(), m_realSize->value()};

    const auto MONITOR = m_monitor.lock();
    return {(MONITOR ? MONITOR->m_position : Vector2D{}) + m_sourcePos, m_sourceSize};
}

CBox CWindowFadeout::renderBoxForFB(const SP<Render::IFramebuffer>& fb) const {
    const auto MONITOR = m_monitor.lock();
    if (!MONITOR || m_sourceSize.x <= 0 || m_sourceSize.y <= 0)
        return {};

    const CBox     BOX   = currentBox();
    const Vector2D SCALE = {BOX.w / m_sourceSize.x, BOX.h / m_sourceSize.y};

    if (fb && fb->m_snapshotLogicalBox && fb->m_snapshotLogicalBox->w > 0.0 && fb->m_snapshotLogicalBox->h > 0.0) {
        const CBox& SNAP = *fb->m_snapshotLogicalBox;
        return {
            ((BOX.x - MONITOR->m_position.x) - ((m_sourcePos.x - SNAP.x) * SCALE.x)) * MONITOR->m_scale,
            ((BOX.y - MONITOR->m_position.y) - ((m_sourcePos.y - SNAP.y) * SCALE.y)) * MONITOR->m_scale,
            (SNAP.w * MONITOR->m_scale) * SCALE.x,
            (SNAP.h * MONITOR->m_scale) * SCALE.y,
        };
    }

    return {((BOX.x - MONITOR->m_position.x) * MONITOR->m_scale) - ((m_sourcePos.x * MONITOR->m_scale) * SCALE.x),
            ((BOX.y - MONITOR->m_position.y) * MONITOR->m_scale) - ((m_sourcePos.y * MONITOR->m_scale) * SCALE.y), MONITOR->m_transformedSize.x * SCALE.x,
            MONITOR->m_transformedSize.y * SCALE.y};
}

CBox CWindowFadeout::renderBox() const {
    return renderBoxForFB(m_framebuffer ? m_framebuffer : m_workspaceFramebuffer);
}

CBox CWindowFadeout::renderBox(Render::eSceneMode mode) const {
    return renderBoxForFB(framebuffer(mode));
}

float CWindowFadeout::alpha() const {
    const float A = m_alpha->value();
    return m_window.expired() ? A : A * A;
}

bool CWindowFadeout::done() const {
    return m_cancelled ||
        (!m_animationGoal && (!m_alpha || (m_alpha->value() == 0.F && !m_alpha->isBeingAnimated())) && (!m_realPosition || !m_realPosition->isBeingAnimated()) &&
         (!m_realSize || !m_realSize->isBeingAnimated()));
}

SFadeoutRenderEffects CWindowFadeout::effects() const {
    auto effects = m_effects;
    effects.dimAroundAlpha *= alpha();

    const auto MONITOR = m_monitor.lock();
    if (MONITOR && !m_window.expired())
        effects.clipBox = currentBox().translate(-MONITOR->m_position).scale(MONITOR->m_scale).round();

    if (m_blur && MONITOR) {
        effects.preBlur = SFadeoutPreBlur{
            .box           = currentBox().translate(-MONITOR->m_position).scale(MONITOR->m_scale).round(),
            .round         = m_rounding * MONITOR->m_scale,
            .roundingPower = m_roundingPower,
            .xray          = m_blurXray,
            .alpha         = std::sqrt(std::max(alpha(), 0.F)),
        };
    }

    return effects;
}

PHLWINDOW CWindowFadeout::followedWindow() const {
    return m_window.lock();
}
