#include "LayerFadeout.hpp"
#include "../../protocols/core/Compositor.hpp"
#include "../rule/BlurRuleEffects.hpp"
#include "../view/LayerSurface.hpp"
#include "../../config/ConfigValue.hpp"
#include "../../config/shared/animation/AnimationTree.hpp"
#include "../../animation/AnimationManager.hpp"
#include "../../output/Monitor.hpp"
#include "../../protocols/LayerShell.hpp"
#include "../../render/Framebuffer.hpp"
#include "../../output/Damage.hpp"

#include <algorithm>
#include <cmath>

using namespace Desktop;
using namespace Desktop::View;

static int layerZIndex(PHLLS layer) {
    const auto MONITOR = layer ? layer->m_monitor.lock() : nullptr;
    if (!MONITOR || layer->m_layer >= MONITOR->m_layerSurfaceLayers.size())
        return 0;

    const auto& LAYERS = MONITOR->m_layerSurfaceLayers[layer->m_layer];
    const auto  IT     = std::ranges::find_if(LAYERS, [&](const auto& other) { return other.lock() == layer; });
    return IT == LAYERS.end() ? 0 : std::distance(LAYERS.begin(), IT);
}

static void damageFadeoutMonitor(PHLMONITORREF monitor) {
    if (const auto MONITOR = monitor.lock(); MONITOR)
        Monitor::Damage::monitor(MONITOR);
}

CBox CLayerFadeout::currentVisibleBox() const {
    if (m_geometry.w <= 0.0 || m_geometry.h <= 0.0)
        return {m_realPosition->value(), m_realSize->value()};

    const Vector2D scale = {m_realSize->value().x / m_geometry.w, m_realSize->value().y / m_geometry.h};
    return {m_realPosition->value().x + m_clipLocal.x * scale.x, m_realPosition->value().y + m_clipLocal.y * scale.y, m_clipLocal.w * scale.x, m_clipLocal.h * scale.y};
}

void CLayerFadeout::damageFadeoutBox() {
    if (m_effects.dimAroundAlpha > 0.F || m_marksBlurDirty) {
        damageFadeoutMonitor(m_monitor);
        if (const auto MONITOR = m_monitor.lock(); MONITOR && m_marksBlurDirty)
            MONITOR->m_blurFBDirty = true;
        return;
    }

    const CBox curr = currentVisibleBox().expand(64.0);
    const CBox box  = m_lastDamageBox ? unionBoxes(*m_lastDamageBox, curr) : curr;
    m_lastDamageBox = curr;
    Monitor::Damage::box(box);
}

SP<CLayerFadeout> CLayerFadeout::create(PHLLS layer, SP<Render::IFramebuffer> snapshot, float sourceAlpha) {
    if (!layer || !snapshot)
        return nullptr;

    const auto MONITOR = layer->m_monitor.lock();
    if (!MONITOR)
        return nullptr;

    auto fadeout           = SP<CLayerFadeout>(new CLayerFadeout());
    fadeout->m_monitor     = MONITOR;
    fadeout->m_framebuffer = snapshot;
    fadeout->m_geometry    = layer->m_geometry;
    fadeout->m_clipLocal   = {{}, layer->m_geometry.size()};
    if (Desktop::Rule::BlurEffects::layerBlurInputRegion(layer->m_ruleApplicator.get()) && layer->m_layerSurface && layer->m_layerSurface->m_surface &&
        !layer->m_layerSurface->m_surface->m_current.inputIsInfinite && layer->m_layerSurface->m_surface->m_current.size.x > 0 &&
        layer->m_layerSurface->m_surface->m_current.size.y > 0 && !layer->m_layerSurface->m_surface->m_current.input.empty()) {
        const auto& surf = layer->m_layerSurface->m_surface->m_current;
        CRegion     roi  = surf.input;
        roi.expand(72.0);
        roi.intersect(0, 0, surf.size.x, surf.size.y);
        CBox ext = roi.getExtents();
        if (ext.w >= 1.0 && ext.h >= 1.0) {
            ext.scale({layer->m_geometry.w / surf.size.x, layer->m_geometry.h / surf.size.y});
            fadeout->m_clipLocal = ext;
        }
    }
    fadeout->m_zIndex = layerZIndex(layer);
    fadeout->m_source = {
        .type          = eFadeoutSource::LAYER,
        .noScreenShare = layer->m_ruleApplicator->noScreenShare().valueOrDefault(),
    };

    static auto PDIMAROUND = CConfigValue<Config::FLOAT>("decoration:dim_around");
    if (*PDIMAROUND && layer->m_ruleApplicator->dimAround().valueOrDefault())
        fadeout->m_effects.dimAroundAlpha = *PDIMAROUND;

    fadeout->m_effects.textureBlur.enabled = layer->shouldBlur();
    if (fadeout->m_effects.textureBlur.enabled) {
        auto& tb       = fadeout->m_effects.textureBlur;
        tb.ignoreAlpha = layer->m_ruleApplicator->ignoreAlpha().valueOr(0.01F);
        tb.blurMask    = Desktop::Rule::BlurEffects::layerBlurMask(layer->m_ruleApplicator.get());
        if (const auto bv = Render::parseBlurVariant(Desktop::Rule::BlurEffects::layerBlurVariant(layer->m_ruleApplicator.get())); bv.has_value())
            tb.blurVariant = *bv;
        if (auto surf = layer->wlSurface(); surf && surf->m_backdrop.active && !surf->m_backdrop.disabled) {
            if (!tb.blurVariant && surf->m_backdrop.variant)
                tb.blurVariant = surf->m_backdrop.variant;
            tb.blurStrength = surf->m_backdrop.strength;
            if (tb.blurMask <= 0.F && surf->m_backdrop.mode == Render::eBlurMode::BLUR_MODE_MASK)
                tb.blurMask = std::max(surf->m_backdrop.strength, 0.001F);
        }
    }

    switch (layer->m_layer) {
        case ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND: fadeout->m_plane = FADEOUT_PLANE_LAYER_BACKGROUND; break;
        case ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM: fadeout->m_plane = FADEOUT_PLANE_LAYER_BOTTOM; break;
        case ZWLR_LAYER_SHELL_V1_LAYER_TOP: fadeout->m_plane = FADEOUT_PLANE_LAYER_TOP; break;
        case ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY: fadeout->m_plane = FADEOUT_PLANE_LAYER_OVERLAY; break;
        default: fadeout->m_plane = FADEOUT_PLANE_LAYER_TOP; break;
    }

    fadeout->m_marksBlurDirty = layer->m_layer == ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND || layer->m_layer == ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM;

    const auto ANIMCTX = layer->m_animationController.animateOut();

    Animation::mgr()->createAnimation(ANIMCTX.pos.from, fadeout->m_realPosition, Config::animationTree()->getAnimationPropertyConfig("layersOut"), AVARDAMAGE_NONE);
    Animation::mgr()->createAnimation(ANIMCTX.size.from, fadeout->m_realSize, Config::animationTree()->getAnimationPropertyConfig("layersOut"), AVARDAMAGE_NONE);
    Animation::mgr()->createAnimation(sourceAlpha, fadeout->m_alpha, Config::animationTree()->getAnimationPropertyConfig("fadeLayersOut"), AVARDAMAGE_NONE);

    const WP<CLayerFadeout> WEAK   = fadeout;
    const auto              DAMAGE = [WEAK](auto) {
        if (const auto FADEOUT = WEAK.lock(); FADEOUT)
            FADEOUT->damageFadeoutBox();
    };
    fadeout->m_realPosition->setUpdateCallback(DAMAGE);
    fadeout->m_realSize->setUpdateCallback(DAMAGE);
    fadeout->m_alpha->setUpdateCallback(DAMAGE);

    fadeout->m_realPosition->setValueAndWarp(ANIMCTX.pos.from);
    fadeout->m_realSize->setValueAndWarp(ANIMCTX.size.from);
    fadeout->m_alpha->setValueAndWarp(sourceAlpha);

    *fadeout->m_realPosition = ANIMCTX.pos.to;
    *fadeout->m_realSize     = ANIMCTX.size.to;
    *fadeout->m_alpha        = ANIMCTX.alpha.to;

    return fadeout;
}

PHLMONITORREF CLayerFadeout::monitor() const {
    return m_monitor;
}

eFadeoutPlane CLayerFadeout::plane() const {
    return m_plane;
}

int CLayerFadeout::zIndex() const {
    return m_zIndex;
}

CBox CLayerFadeout::renderBox() const {
    const auto MONITOR = m_monitor.lock();
    if (!MONITOR || m_geometry.w == 0 || m_geometry.h == 0)
        return {};

    const Vector2D SCALE = {m_realSize->value().x / m_geometry.w, m_realSize->value().y / m_geometry.h};

    return {((m_realPosition->value().x - MONITOR->m_position.x) * MONITOR->m_scale) - (((m_geometry.x - MONITOR->m_position.x) * MONITOR->m_scale) * SCALE.x),
            ((m_realPosition->value().y - MONITOR->m_position.y) * MONITOR->m_scale) - (((m_geometry.y - MONITOR->m_position.y) * MONITOR->m_scale) * SCALE.y),
            MONITOR->m_transformedSize.x * SCALE.x, MONITOR->m_transformedSize.y * SCALE.y};
}

float CLayerFadeout::alpha() const {
    return m_alpha->value();
}

bool CLayerFadeout::done() const {
    return m_alpha->value() == 0.F && !m_alpha->isBeingAnimated() && !m_realPosition->isBeingAnimated() && !m_realSize->isBeingAnimated();
}

SFadeoutRenderEffects CLayerFadeout::effects() const {
    auto effects = m_effects;
    effects.dimAroundAlpha *= alpha();

    if (effects.textureBlur.enabled)
        effects.textureBlur.alpha = std::sqrt(std::max(alpha(), 0.F));

    if (const auto MONITOR = m_monitor.lock()) {
        CBox clip = currentVisibleBox().translate(-MONITOR->m_position).scale(MONITOR->m_scale).round();
        clip      = clip.intersection({{}, MONITOR->m_transformedSize});
        if (clip.w >= 1.0 && clip.h >= 1.0)
            effects.clipBox = clip;
    }

    return effects;
}
