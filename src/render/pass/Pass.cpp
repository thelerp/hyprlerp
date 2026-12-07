#include "Pass.hpp"
#include "../SceneResources.hpp"
#include "../OpenGL.hpp"
#include "../transformer/Transformer.hpp"
#include <algorithm>
#include <ranges>
#include "../../Compositor.hpp"
#include "../../config/ConfigValue.hpp"
#include "../../desktop/view/WLSurface.hpp"
#include "../../managers/SeatManager.hpp"
#include "../../managers/eventLoop/EventLoopManager.hpp"
#include "../../render/Renderer.hpp"
#include "../../desktop/state/FocusState.hpp"
#include "../../protocols/core/Compositor.hpp"
#include "../../state/MonitorState.hpp"
#include "RectPassElement.hpp"
#include "SurfacePassElement.hpp"
#include "ClearPassElement.hpp"
#include "TexPassElement.hpp"
#include "BorderPassElement.hpp"
#include "ShadowPassElement.hpp"
#include "InnerGlowPassElement.hpp"
#include "RendererHintsPassElement.hpp"
#include "BackdropScopePassElement.hpp"
#include "../BackdropHash.hpp"
#include "../decorations/CHyprDropShadowDecoration.hpp"
#include "../decorations/CHyprInnerGlowDecoration.hpp"
#include "macros.hpp"
#include <cmath>

using namespace Render;

namespace {
    namespace BH = Render::BackdropHash;

    CRegion elementLiveBlurRegion(IPassElement* el, CRenderContext& ctx) {
        if (el->type() == EK_SURFACE)
            return static_cast<CSurfacePassElement*>(el)->liveBlurRegion(ctx);
        const auto BB = el->boundingBox(ctx);
        return BB ? CRegion{*BB} : CRegion{};
    }

    CRegion elementLiveBlurPixelRegion(IPassElement* el, CRenderContext& ctx, double scale) {
        if (el->type() == EK_SURFACE) {
            const auto REG = static_cast<CSurfacePassElement*>(el)->liveBlurRegion(ctx);
            CRegion    out;
            REG.forEachRect([&](const auto& rect) { out.add(pixelBoxForLogical(CBox(rect.x1, rect.y1, rect.x2 - rect.x1, rect.y2 - rect.y1), scale)); });
            return out;
        }
        const auto BB = el->boundingBox(ctx);
        RASSERT(BB, "No bounding box for an element with live blur is illegal");
        return CRegion{pixelBoxForLogical(*BB, scale)};
    }

    bool hasActiveRenderModif(const SRenderModifData& modif) {
        return modif.enabled && !modif.modifs.empty();
    }

    bool mixBackdropElement(uint64_t& h, IPassElement* el, CRenderContext& ctx, const PHLMONITOR& pMonitor, const CBox& queryBox, uint64_t selfBackdropHash) {
        const auto type = el->type();
        switch (type) {
            case EK_BORDER: {
                const auto* border = static_cast<const CBorderPassElement*>(el);
                const CBox  physBB = border->m_data.box.copy().expand(std::ceil(border->m_data.borderSize * pMonitor->m_scale) + 2.0);
                if (physBB.intersection(queryBox).empty())
                    return true;
                BH::mix(h, sc<uint64_t>(EK_BORDER));
                BH::mixBox(h, border->m_data.box);
                BH::mix(h, sc<uint64_t>(border->m_data.borderSize));
                BH::mixRadii(h, border->m_data.round);
                BH::mixRadii(h, border->m_data.outerRound);
                BH::mixFloat(h, border->m_data.roundingPower);
                BH::mixFloat(h, border->m_data.a);
                BH::mixGradient(h, border->m_data.grad1);
                if (border->m_data.hasGrad2) {
                    BH::mix(h, 1ULL);
                    BH::mixFloat(h, border->m_data.lerp);
                    BH::mixGradient(h, border->m_data.grad2);
                }
                return true;
            }
            case EK_SHADOW:
            case EK_INNER_GLOW: {
                CBox     physBB;
                uint64_t decoHash = 0;
                bool     visible  = false;
                if (type == EK_SHADOW) {
                    const auto* shadow = static_cast<const CShadowPassElement*>(el);
                    if (const auto deco = shadow->m_data.deco.lock())
                        visible = deco->peekBackdropFingerprint(pMonitor, shadow->m_data.a, shadow->m_data.presentation, physBB, decoHash);
                } else {
                    const auto* glow = static_cast<const CInnerGlowPassElement*>(el);
                    if (const auto deco = glow->m_data.deco.lock())
                        visible = deco->peekBackdropFingerprint(pMonitor, glow->m_data.a, glow->m_data.presentation, physBB, decoHash);
                }
                if (!visible || physBB.intersection(queryBox).empty())
                    return true;
                BH::mix(h, sc<uint64_t>(type));
                BH::mix(h, decoHash);
                return true;
            }
            case EK_CLEAR: {
                const auto* clr = static_cast<const CClearPassElement*>(el);
                BH::mix(h, sc<uint64_t>(EK_CLEAR));
                BH::mixColor(h, clr->m_data.color);
                return true;
            }
            default: break;
        }

        const auto bb = el->boundingBox(ctx);
        if (!bb)
            return false;
        if (bb->copy().scale(pMonitor->m_scale).intersection(queryBox).empty())
            return true;

        BH::mix(h, sc<uint64_t>(type));
        switch (type) {
            case EK_RECT: {
                const auto* rect = static_cast<const CRectPassElement*>(el);
                BH::mixBox(h, rect->m_data.box);
                BH::mixBox(h, rect->m_data.clipBox);
                BH::mixColor(h, rect->m_data.color);
                BH::mixRadii(h, rect->m_data.round);
                BH::mix(h, rect->m_data.blur ? 1ULL : 0ULL);
                if (rect->m_data.blur) {
                    if (selfBackdropHash == 0)
                        return false;
                    BH::mix(h, selfBackdropHash);
                }
                return true;
            }
            case EK_TEXTURE: {
                const auto* tex = static_cast<const CTexPassElement*>(el);
                BH::mix(h, reinterpret_cast<uintptr_t>(tex->m_data.tex.get()));
                if (tex->m_data.surface)
                    BH::mix(h, tex->m_data.surface->commitSerial());
                BH::mixBox(h, tex->m_data.box);
                BH::mixBox(h, tex->m_data.clipBox);
                BH::mixFloat(h, tex->m_data.a);
                BH::mixFloat(h, tex->m_data.overallA);
                BH::mixRadii(h, tex->m_data.round);
                BH::mix(h, tex->m_data.blur ? 1ULL : 0ULL);
                if (tex->m_data.blur) {
                    if (selfBackdropHash == 0)
                        return false;
                    BH::mix(h, selfBackdropHash);
                }
                return true;
            }
            case EK_SURFACE: {
                auto*       surf = static_cast<CSurfacePassElement*>(el);
                const auto& d    = surf->m_data;
                BH::mix(h, reinterpret_cast<uintptr_t>(d.surface.get()));
                BH::mix(h, reinterpret_cast<uintptr_t>(d.texture.get()));
                if (d.surface)
                    BH::mix(h, d.surface->commitSerial());
                BH::mixBox(h, surf->getTexBox());
                BH::mixBox(h, d.clipBox);
                BH::mixFloat(h, d.alpha);
                BH::mixFloat(h, d.fadeAlpha);
                if (auto ps = Desktop::View::CWLSurface::fromResource(d.surface)) {
                    BH::mixFloat(h, ps->m_alphaModifier);
                    BH::mixFloat(h, ps->m_overallOpacity);
                }
                BH::mixRadii(h, d.rounding);
                BH::mix(h, (d.blur ? 1ULL : 0ULL) | (d.liquid ? 2ULL : 0ULL) | (d.useBlurShapes ? 4ULL : 0ULL));
                BH::mixFloat(h, d.blurMask);
                if (d.useBlurShapes) {
                    BH::mix(h, sc<uint64_t>(d.blurShapes.size()));
                    for (const auto& sh : d.blurShapes) {
                        BH::mixBox(h, sh.box);
                        BH::mixRadii(h, sh.radius);
                        BH::mixFloat(h, sh.alpha);
                    }
                }
                if (surf->needsLiveBlurCached) {
                    if (selfBackdropHash == 0)
                        return false;
                    BH::mix(h, selfBackdropHash);
                }
                return true;
            }
            default: return false;
        }
    }
}

bool CRenderPass::empty() const {
    return false;
}

bool CRenderPass::single() const {
    return m_passElements.size() == 1;
}

bool CRenderPass::needsLiveBlur(CRenderContext& ctx) {
    return std::ranges::any_of(m_passElements, [&ctx](const auto& el) { return el.element->needsLiveBlur(ctx); });
}

bool CRenderPass::needsPrecomputeBlur(CRenderContext& ctx) {
    return std::ranges::any_of(m_passElements, [&ctx](const auto& el) { return el.element->needsPrecomputeBlur(ctx); });
}

void CRenderPass::add(UP<IPassElement>&& el) {
    m_passElements.emplace_back(SPassElementData{.element = std::move(el)});
}

void CRenderPass::simplify(CRenderContext& ctx, bool willBlur, const CRegion& liveBlurRegion) {
    const auto  pMonitor   = ctx.m_data.pMonitor;
    static auto PDEBUGPASS = CConfigValue<Config::BOOL>("debug:pass");

    // TODO: use precompute blur for instances where there is nothing in between

    CRegion newDamage = m_damage.copy().intersect(CBox{{}, pMonitor->m_transformedSize});
    for (auto& el : m_passElements | std::views::reverse) {

        if (newDamage.empty() && !el.element->undiscardable(ctx)) {
            el.discard = true;
            continue;
        }

        auto bb1 = el.element->boundingBox(ctx);
        if (!bb1 || newDamage.empty()) {
            el.elementDamage = newDamage;
            continue;
        }

        const auto bb = pixelBoxForLogical(*bb1, pMonitor->m_scale);

        // drop if empty
        if (CRegion copy = newDamage.copy(); copy.intersect(bb).empty()) {
            el.discard = true;
            continue;
        }

        el.elementDamage = newDamage;

        auto opaque = el.element->opaqueRegion(ctx);

        if (!opaque.empty()) {
            // scale and rounding is very particular so we have to use CBoxes scale and round functions
            if (pixman_region32_n_rects(opaque.pixman()) == 1)
                opaque = opaque.getExtents().scale(pMonitor->m_scale).round();
            else {
                CRegion scaledRegion;
                opaque.forEachRect([&scaledRegion, pMonitor](const auto& RECT) {
                    scaledRegion.add(CBox(RECT.x1, RECT.y1, RECT.x2 - RECT.x1, RECT.y2 - RECT.y1).scale(pMonitor->m_scale).round());
                });
                opaque = scaledRegion;
            }

            // if this intersects the liveBlur region, allow live blur to operate correctly.
            // do not occlude a border near it.
            if (willBlur) {
                if (auto infringement = opaque.copy().intersect(liveBlurRegion); !infringement.empty()) {
                    // eh, this is not the correct solution, but it will do...
                    // TODO: is this *easily* fixable?
                    opaque.subtract(infringement);
                }
            }
            newDamage.subtract(opaque);
            if (*PDEBUGPASS)
                m_occludedRegions.emplace_back(opaque);
        }
    }

    if (*PDEBUGPASS) {
        for (auto& el2 : m_passElements) {
            if (!el2.element->needsLiveBlurCached)
                continue;

            auto blurReg = elementLiveBlurPixelRegion(el2.element.get(), ctx, pMonitor->m_scale);
            if (!blurReg.empty())
                m_totalLiveBlurRegion.add(blurReg);
        }
    }
}

void CRenderPass::clear() {
    m_passElements.clear();
    m_damage.clear();
    m_occludedRegions.clear();
    m_totalLiveBlurRegion.clear();
}

void CRenderPass::planBackdropScopes(CRenderContext& ctx) {
    struct SScopeTrack {
        bool    hadDrawBeforeBlur = false;
        int     blurCount         = 0;
        CRegion pendingBlur;
    };

    CBackdropScopePlanner    planner;
    std::vector<SScopeTrack> tracks;
    const CBox               bounds = {{}, ctx.m_data.pMonitor->m_transformedSize};

    for (auto& el : m_passElements) {
        if (el.element->type() != EK_BACKDROP_SCOPE) {
            if (el.discard || el.elementDamage.empty())
                continue;

            if (el.element->needsLiveBlurCached) {
                auto reg = elementLiveBlurRegion(el.element.get(), ctx);
                if (!reg.empty()) {
                    reg.scale(ctx.m_data.pMonitor->m_scale);
                    reg.intersect(el.elementDamage);
                    if (!reg.empty() && !tracks.empty()) {
                        auto& top = tracks.back();
                        top.blurCount++;
                        top.pendingBlur.add(reg);
                        if (top.hadDrawBeforeBlur || top.blurCount > 1) {
                            planner.addLiveBlur(top.pendingBlur);
                            top.pendingBlur.clear();
                        }
                    }
                }
            } else if (!tracks.empty()) {
                const auto type = el.element->type();
                if (type != EK_HINTS && type != EK_PRE_BLUR)
                    tracks.back().hadDrawBeforeBlur = true;
            }
            continue;
        }

        const auto marker = sc<CBackdropScopePassElement*>(el.element.get());
        const auto scope  = marker->scope();
        RASSERT(scope, "Backdrop scope marker has no scope");

        if (marker->action() == CBackdropScopePassElement::eAction::BEGIN) {
            planner.begin(scope);
            tracks.emplace_back();
        } else {
            planner.end(scope, bounds);
            tracks.pop_back();
        }
    }

    RASSERT(planner.empty(), "Unclosed backdrop scope marker");
}

CRegion CRenderPass::render(CRenderContext& ctx, const CRegion& damage_) {
    const auto  pMonitor   = ctx.m_data.pMonitor;
    static auto PDEBUGPASS = CConfigValue<Config::BOOL>("debug:pass");

    // single pass: cache blur results and gather aggregate info
    bool    willBlur = false, willDisableSimplification = false, willPrecomputeBlur = false, requiresFullDamage = false, conditionalPreBlur = false;
    CRegion blurRegion;
    for (auto& el : m_passElements) {
        el.element->needsLiveBlurCached       = el.element->needsLiveBlur(ctx);
        el.element->needsPrecomputeBlurCached = el.element->needsPrecomputeBlur(ctx);

        if (el.element->needsLiveBlurCached) {
            auto blurReg = elementLiveBlurPixelRegion(el.element.get(), ctx, pMonitor->m_scale);
            if (!blurReg.empty()) {
                willBlur = true;
                blurRegion.add(blurReg);
            } else {
                el.element->needsLiveBlurCached = false;
            }
        }

        if (el.element->needsPrecomputeBlurCached)
            willPrecomputeBlur = true;

        if (ctx.readOnlyEffects() && el.element->type() == EK_PRE_BLUR) {
            conditionalPreBlur = true;
            continue;
        }

        if (el.element->disableSimplification(ctx))
            willDisableSimplification = true;

        if (el.element->requiresFullDamage(ctx))
            requiresFullDamage = true;
    }

    if (conditionalPreBlur && willPrecomputeBlur) {
        willDisableSimplification = true;
        requiresFullDamage        = true;
    }

    m_damage = *PDEBUGPASS ? CRegion{CBox{{}, {INT32_MAX, INT32_MAX}}} : requiresFullDamage ? CRegion{CBox{{}, pMonitor->m_transformedSize}} : damage_.copy();
    if (*PDEBUGPASS) {
        m_occludedRegions.clear();
        m_totalLiveBlurRegion = CRegion{};
    }

    if (m_damage.empty()) {
        ctx.m_data.damage      = m_damage;
        ctx.m_data.finalDamage = m_damage;
        return m_damage;
    }

    if (!*PDEBUGPASS && m_debugData.present)
        m_debugData = {false};
    else if (*PDEBUGPASS && !m_debugData.present) {
        m_debugData.present           = true;
        m_debugData.keyboardFocusText = g_pHyprRenderer->renderText("keyboard", Colors::WHITE, 12);
        m_debugData.pointerFocusText  = g_pHyprRenderer->renderText("pointer", Colors::WHITE, 12);
        m_debugData.lastWindowText    = g_pHyprRenderer->renderText("lastWindow", Colors::WHITE, 12);
    }

    // precompute the expanded live blur region for simplify() to use
    CRegion liveBlurRegion;
    if (willBlur && !*PDEBUGPASS) {
        // save a copy for simplify's occlusion test before we mutate for damage expansion
        liveBlurRegion = blurRegion.copy();
        g_pHyprRenderer->expandBlurDamage(liveBlurRegion, 2.F);

        // Expand damage before intersecting so damage adjacent to blur/refraction updates its edges.
        CRegion affectedBlur = m_damage.copy();
        g_pHyprRenderer->expandBlurDamage(affectedBlur);
        affectedBlur.intersect(blurRegion);

        ctx.m_data.finalDamage = affectedBlur.copy().add(m_damage);

        g_pHyprRenderer->expandBlurDamage(affectedBlur, 1.5F);

        m_damage = affectedBlur.copy().add(m_damage);
    } else
        ctx.m_data.finalDamage = m_damage;

    if (ctx.m_data.noSimplify || willDisableSimplification) {
        for (auto& el : m_passElements) {
            el.elementDamage = m_damage;
        }
    } else
        simplify(ctx, willBlur, liveBlurRegion);

    planBackdropScopes(ctx);

    if (ctx.sceneResources())
        ctx.sceneResources()->setBlurQueued(willPrecomputeBlur);
    else if (ctx.m_data.pMonitor)
        ctx.m_data.pMonitor->m_blurFBShouldRender = willPrecomputeBlur;

    if (m_passElements.empty())
        return {};

    const bool providerIsAnimated = g_pHyprRenderer->blurProviderIsAnimated(ctx);
    CRegion    animatedBlurDamage;
    bool       usesPrecomputedBlur = false;

    std::vector<uint64_t> backdropHashes(m_passElements.size(), 0);
    if (willBlur && !ctx.readOnlyEffects() && ctx.m_mode == RENDER_MODE_NORMAL && !hasActiveRenderModif(ctx.m_data.renderModif) && pMonitor) {
        const auto mon               = pMonitor.lock();
        const CBox monBounds         = {{}, mon->m_transformedSize};
        bool       activeRenderModif = false;

        for (size_t i = 0; i < m_passElements.size(); ++i) {
            const auto& el = m_passElements[i];
            if (el.element->type() == EK_HINTS) {
                const auto* hints = static_cast<const CRendererHintsPassElement*>(el.element.get());
                if (hints->m_data.renderModif.has_value())
                    activeRenderModif = hasActiveRenderModif(*hints->m_data.renderModif);
                continue;
            }
            if (activeRenderModif || el.discard || !el.element->needsLiveBlurCached || el.elementDamage.empty())
                continue;

            CRegion queryReg = elementLiveBlurRegion(el.element.get(), ctx);
            if (queryReg.empty())
                continue;
            queryReg.scale(mon->m_scale);
            g_pHyprRenderer->expandBlurDamage(queryReg);
            queryReg.intersect(monBounds);
            if (queryReg.empty())
                continue;
            const CBox queryBox = queryReg.getExtents();

            uint64_t h                = BH::SEED;
            bool     cacheable        = true;
            bool     belowRenderModif = false;
            for (size_t j = 0; j < i; ++j) {
                const auto& below = m_passElements[j];
                if (below.discard)
                    continue;
                const auto btype = below.element->type();
                if (btype == EK_HINTS) {
                    const auto* hints = static_cast<const CRendererHintsPassElement*>(below.element.get());
                    if (hints->m_data.renderModif.has_value())
                        belowRenderModif = hasActiveRenderModif(*hints->m_data.renderModif);
                    continue;
                }
                if (btype == EK_BACKDROP_SCOPE || btype == EK_PRE_BLUR)
                    continue;
                if (belowRenderModif || !mixBackdropElement(h, below.element.get(), ctx, mon, queryBox, backdropHashes[j])) {
                    cacheable = false;
                    break;
                }
            }
            if (cacheable)
                backdropHashes[i] = h ? h : 1ULL;
        }
    }

    for (size_t i = 0; i < m_passElements.size(); ++i) {
        auto& el = m_passElements[i];
        if (el.discard) {
            el.element->discard(ctx);
            continue;
        }

        ctx.m_data.damage  = el.elementDamage;
        ctx.m_backdropHash = backdropHashes[i];
        g_pHyprRenderer->draw(ctx, el.element, el.elementDamage);
        ctx.m_backdropHash = 0;

        if (!providerIsAnimated || (!el.element->needsLiveBlurCached && !el.element->needsPrecomputeBlurCached))
            continue;

        const auto BB = el.element->boundingBox(ctx);
        if (!BB)
            animatedBlurDamage.add(CBox{{}, pMonitor->m_transformedSize});
        else {
            auto box = BB->copy().scale(pMonitor->m_scale);
            ctx.m_data.renderModif.applyToBox(box);
            animatedBlurDamage.add(pixelBoxForLogical(box, 1.0));
        }

        usesPrecomputedBlur = usesPrecomputedBlur || el.element->needsPrecomputeBlurCached;
    }

    animatedBlurDamage.intersect(CBox{{}, pMonitor->m_transformedSize});
    g_pHyprRenderer->scheduleFrameForAnimatedBlur(ctx, animatedBlurDamage, usesPrecomputedBlur);

    if (*PDEBUGPASS) {
        renderDebugData(ctx);
        if (!ctx.readOnlyEffects())
            g_pEventLoopManager->doLater([] {
                for (auto& m : State::monitorState()->monitors()) {
                    g_pHyprRenderer->damageMonitor(m);
                }
            });
    }

    ctx.m_data.damage = m_damage;
    return m_damage;
}

void CRenderPass::renderDebugData(CRenderContext& ctx) {
    const auto pMonitor = ctx.m_data.pMonitor;
    CBox       box      = {{}, pMonitor->m_transformedSize};
    for (const auto& rg : m_occludedRegions) {
        g_pHyprRenderer->draw(ctx, CRectPassElement::SRectData{.box = box, .color = Colors::RED.modifyA(0.1F)}, rg);
    }

    g_pHyprRenderer->draw(ctx, CRectPassElement::SRectData{.box = box, .color = Colors::GREEN.modifyA(0.1F)}, m_totalLiveBlurRegion);

    std::unordered_map<CWLSurfaceResource*, float> offsets;

    // render focus stuff
    auto renderHLSurface = [&ctx, &offsets, pMonitor, this](SP<ITexture> texture, SP<CWLSurfaceResource> surface, const CHyprColor& color) {
        if (!surface || !texture)
            return;

        auto hlSurface = Desktop::View::CWLSurface::fromResource(surface);
        if (!hlSurface)
            return;

        auto bb = hlSurface->getSurfaceBoxGlobal();

        if (!bb.has_value())
            return;

        CBox box = bb->copy().translate(-pMonitor->m_position).scale(pMonitor->m_scale);

        if (box.intersection(CBox{{}, pMonitor->m_size}).empty())
            return;

        g_pHyprRenderer->draw(ctx, CRectPassElement::SRectData{.box = box, .color = color}, m_damage);

        if (offsets.contains(surface.get()))
            box.translate(Vector2D{0.F, offsets[surface.get()]});
        else
            offsets[surface.get()] = 0;

        box = {box.pos(), texture->m_size};

        g_pHyprRenderer->draw(ctx,
                              CRectPassElement::SRectData{
                                  .box   = box,
                                  .color = color,
                                  .round = std::min(5.0, box.size().y),
                              },
                              m_damage);

        g_pHyprRenderer->draw(ctx, CTexPassElement::SRenderData{.tex = texture, .box = box}, m_damage);

        offsets[surface.get()] += texture->m_size.y;
    };

    renderHLSurface(m_debugData.keyboardFocusText, g_pSeatManager->m_state.keyboardFocus.lock(), Colors::PURPLE.modifyA(0.1F));
    renderHLSurface(m_debugData.pointerFocusText, g_pSeatManager->m_state.pointerFocus.lock(), Colors::ORANGE.modifyA(0.1F));
    if (Desktop::focusState()->window())
        renderHLSurface(m_debugData.lastWindowText, Desktop::focusState()->window()->wlSurface()->resource(), Colors::LIGHT_BLUE.modifyA(0.1F));

    if (g_pSeatManager->m_state.pointerFocus) {
        if (g_pSeatManager->m_state.pointerFocus->m_current.effectiveInputRegion().getExtents().size() != g_pSeatManager->m_state.pointerFocus->m_current.size) {
            auto hlSurface = Desktop::View::CWLSurface::fromResource(g_pSeatManager->m_state.pointerFocus.lock());
            if (hlSurface) {
                auto BOX = hlSurface->getSurfaceBoxGlobal();
                if (BOX) {
                    g_pHyprRenderer->draw(ctx, CRectPassElement::SRectData{.box = box, .color = CHyprColor{0.8F, 0.8F, 0.2F, 0.4F}}, m_damage);
                }
            }
        }
    }

    const auto DISCARDED_ELEMENTS = std::ranges::count_if(m_passElements, [](const auto& e) { return e.discard; });
    auto tex = g_pHyprRenderer->renderText(std::format("occlusion layers: {}\npass elements: {} ({} discarded)\nviewport: {:X0}", m_occludedRegions.size(), m_passElements.size(),
                                                       DISCARDED_ELEMENTS, pMonitor->m_transformedSize),
                                           Colors::WHITE, 12);

    if (tex)
        g_pHyprRenderer->draw(ctx,
                              CTexPassElement::SRenderData{
                                  .tex = tex,
                                  .box = CBox{{0.F, pMonitor->m_size.y - tex->m_size.y}, tex->m_size}.scale(pMonitor->m_scale),
                              },
                              m_damage);

    std::string passStructure;
    auto        yn   = [](const bool val) -> const char* { return val ? "yes" : "no"; };
    auto        tick = [](const bool val) -> const char* { return val ? "✔" : "✖"; };
    for (const auto& el : m_passElements | std::views::reverse) {
        passStructure += std::format("{} {} (bb: {} op: {}, pb: {}, lb: {})\n", tick(!el.discard), el.element->passName(), yn(el.element->boundingBox(ctx).has_value()),
                                     yn(!el.element->opaqueRegion(ctx).empty()), yn(el.element->needsPrecomputeBlurCached), yn(el.element->needsLiveBlurCached));
    }

    if (!passStructure.empty())
        passStructure.pop_back();

    tex = g_pHyprRenderer->renderText(passStructure, Colors::WHITE, 12);
    if (tex)
        g_pHyprRenderer->draw(ctx,
                              CTexPassElement::SRenderData{
                                  .tex = tex,
                                  .box = CBox{{pMonitor->m_size.x - tex->m_size.x, pMonitor->m_size.y - tex->m_size.y}, tex->m_size}.scale(pMonitor->m_scale),
                              },
                              m_damage);
}

void CRenderPass::removeAllOfType(const std::string& type) {
    std::erase_if(m_passElements, [&type](const auto& e) { return e.element->passName() == type; });
}
