#include "MissionControl.hpp"
#include "MissionControlLayout.hpp"

#include "../config/ConfigValue.hpp"
#include "../config/shared/complex/ComplexDataTypes.hpp"
#include "../desktop/rule/windowRule/WindowRuleApplicator.hpp"
#include "../desktop/state/FocusState.hpp"
#include "../desktop/state/WindowState.hpp"
#include "../desktop/view/LayerSurface.hpp"
#include "../desktop/view/WLSurface.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../desktop/view/window/WindowPresentation.hpp"
#include "../event/EventBus.hpp"
#include "../fullscreen/FullscreenController.hpp"
#include "../output/Monitor.hpp"
#include "../protocols/LayerShell.hpp"
#include "../render/Context.hpp"
#include "../render/OpenGL.hpp"
#include "../render/Renderer.hpp"
#include "../render/Texture.hpp"
#include "../render/gl/GLFramebuffer.hpp"
#include <drm_fourcc.h>
#include "../render/decorations/DecorationPositioner.hpp"
#include "../render/decorations/IHyprWindowDecoration.hpp"
#include "../render/pass/BorderPassElement.hpp"
#include "../render/pass/RectPassElement.hpp"
#include "../render/pass/RendererHintsPassElement.hpp"
#include "../render/pass/TexPassElement.hpp"
#include "../render/scene/SceneSelection.hpp"
#include "../state/workspace/State.hpp"
#include "../workspace/HLWorkspace.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <functional>
#include <numeric>

using namespace Hyprutils::Math;

namespace {
    constexpr double THUMB_MAX_HEIGHT  = 84.0;
    constexpr double THUMB_TOP_MARGIN  = 16.0;
    constexpr double THUMB_SPACING     = 18.0;
    constexpr double ADD_WIDTH_IDLE    = 48.0;
    constexpr double ADD_WIDTH_HOVER   = 68.0;
    constexpr double CANVAS_MARGIN_X   = 48.0;
    constexpr double CANVAS_MARGIN_TOP = 26.0;
    constexpr double CANVAS_GAP        = 26.0;
    constexpr size_t TEXT_CACHE_LIMIT  = 64;

    void             mixHash(uint64_t& h, uint64_t v) {
        h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    }

    enum class eStackBucket : uint8_t {
        OFF_WORKSPACE = 0,
        TILED,
        TILED_FOCUSED,
        FLOATING,
        FULLSCREEN,
        OVER_FULLSCREEN,
        PINNED,
    };

    eStackBucket cardStackBucket(const PHLWINDOW& w, const PHLWORKSPACE& ws, CMissionControl::eMode mode, bool hasFs, bool sharedStack, const PHLWINDOW& focused) {
        if (!w || (mode == CMissionControl::eMode::EXPOSE && ws && w->m_workspace != ws))
            return eStackBucket::OFF_WORKSPACE;

        if (w->isFloating() && (w->m_state & Desktop::View::WINDOW_STATE_PINNED))
            return eStackBucket::PINNED;

        if (hasFs) {
            const bool isWsFs = Fullscreen::controller()->isFullscreen(w) && !(w->isFloating() && Fullscreen::controller()->isFullscreen(w, Fullscreen::FSMODE_MAXIMIZED));
            if (isWsFs)
                return eStackBucket::FULLSCREEN;
            if (w->isFloating() && w->shouldRenderOverFullscreen())
                return eStackBucket::OVER_FULLSCREEN;
            return w->isFloating() ? eStackBucket::FLOATING : eStackBucket::TILED;
        }

        if (sharedStack)
            return eStackBucket::TILED_FOCUSED;

        if (w->isFloating())
            return eStackBucket::FLOATING;

        return (w == focused) ? eStackBucket::TILED_FOCUSED : eStackBucket::TILED;
    }

    const CHyprColor ACCENT_BLUE{0.08, 0.52, 1.0, 1.0};
    const CHyprColor ACCENT_HOVER{0.18, 0.56, 1.0, 1.0};
    const CHyprColor ACCENT_DROP{0.24, 0.66, 1.0, 1.0};

    bool             isShellBarNamespace(const std::string& ns) {
        return ns == "lerp-bar" || ns == "lerp-bar-bg" || ns == "lerp-bar-strip" || ns == "lerp-overview";
    }

    uint32_t packColorRgba(const CHyprColor& c) {
        const auto ch = [](double v) -> uint32_t { return static_cast<uint32_t>(std::clamp(std::lround(v * 255.0), 0L, 255L)); };
        return (ch(c.r) << 24) | (ch(c.g) << 16) | (ch(c.b) << 8) | ch(c.a);
    }

    void pushRoundedBackdrop(Render::CRenderContext& ctx, const SP<Render::ITexture>& wallTex, const CBox& boxPx, int roundPx, float alpha, const CHyprColor& fallbackColor) {
        if (wallTex) {
            CTexPassElement::SRenderData wtd;
            wtd.tex   = wallTex;
            wtd.box   = boxPx;
            wtd.a     = alpha;
            wtd.round = roundPx;
            Render::renderer()->addPassElement(ctx, makeUnique<CTexPassElement>(std::move(wtd)));
            return;
        }

        CRectPassElement::SRectData fb;
        fb.box   = boxPx;
        fb.color = fallbackColor.modifyA(fallbackColor.a * alpha);
        fb.round = roundPx;
        Render::renderer()->addPassElement(ctx, makeUnique<CRectPassElement>(fb));
    }

    void pushTextCentered(Render::CRenderContext& ctx, const SP<Render::ITexture>& tex, const CBox& containerPx, float alpha, double yBiasPx = 0.0) {
        if (!tex)
            return;

        CTexPassElement::SRenderData td;
        td.tex = tex;
        td.box = {
            std::round(containerPx.x + (containerPx.w - tex->m_size.x) * 0.5),
            std::round(containerPx.y + (containerPx.h - tex->m_size.y) * 0.5 + yBiasPx),
            tex->m_size.x,
            tex->m_size.y,
        };
        td.a = alpha;
        Render::renderer()->addPassElement(ctx, makeUnique<CTexPassElement>(std::move(td)));
    }

    // Bakes ONLY the top shelf strip (e.g. 3840x204 -> 1280x68 = 340 KB) from mainFB
    // right after wallpaper + bottom layers render, avoiding full-4K CPreBlurElement (33 MB).
    class CShelfPreBlurPass : public IPassElement {
      public:
        CShelfPreBlurPass(SP<Render::IFramebuffer> dstFB, int shelfHPx, uint64_t sig, uint64_t* outSig, bool* outValid) :
            m_dstFB(std::move(dstFB)), m_shelfHPx(shelfHPx), m_sig(sig), m_outSig(outSig), m_outValid(outValid) {}

        std::vector<UP<IPassElement>> draw(Render::CRenderContext& ctx) override {
            if (ctx.readOnlyEffects() || !m_dstFB || !m_dstFB->isAllocated())
                return {};
            const auto GL      = Render::renderer()->glBackend();
            const auto monitor = ctx.m_data.pMonitor.lock();
            if (!GL || !monitor || m_shelfHPx <= 0)
                return {};

            const int     monW = static_cast<int>(monitor->m_transformedSize.x);
            const int     monH = static_cast<int>(monitor->m_transformedSize.y);
            const int     shPx = std::clamp(m_shelfHPx, 1, std::max(1, monH));

            const auto    prevFbSize   = ctx.m_data.fbSize;
            const auto    prevDamage   = ctx.m_data.damage;
            const auto    prevClip     = ctx.m_data.clipBox;
            const auto    prevTransDmg = ctx.m_data.transformDamage;
            const auto    prevProjType = ctx.m_data.projectionType;
            const auto    prevModif    = ctx.m_data.renderModif;
            const bool    prevBlend    = GL->blendEnabled();

            const CRegion stripDamage{0, 0, monW, shPx};
            ctx.m_data.renderModif = {};
            ctx.m_data.clipBox     = {};
            ctx.m_data.damage      = stripDamage;

            const auto blurredFB  = Render::renderer()->blurMainFramebuffer(ctx, 1.0F, stripDamage);
            const auto blurredTex = blurredFB ? blurredFB->getTexture() : nullptr;

            if (blurredTex && blurredTex->ok()) {
                const int    dstW   = static_cast<int>(m_dstFB->m_size.x);
                const int    dstH   = static_cast<int>(m_dstFB->m_size.y);
                const double scaleX = m_dstFB->m_size.x / std::max(1.0, monitor->m_transformedSize.x);
                const double scaleY = m_dstFB->m_size.y / static_cast<double>(shPx);
                const CBox   srcDst{0.0, 0.0, monitor->m_transformedSize.x * scaleX, monitor->m_transformedSize.y * scaleY};
                {
                    auto guard = Render::renderer()->bindTempFB(ctx, m_dstFB);
                    Render::renderer()->setProjectionType(ctx, m_dstFB->m_size);
                    ctx.m_data.transformDamage = false;
                    ctx.m_data.clipBox         = {};
                    ctx.m_data.renderModif     = {};
                    ctx.m_data.damage          = CRegion{0, 0, dstW, dstH};
                    GL->setViewport(0, 0, dstW, dstH);
                    GL->disableScissor();
                    GL->blend(false);
                    GL->renderTexture(ctx, blurredTex, srcDst, {.damage = &ctx.m_data.damage, .a = 1.0F});
                    // Pre-composite the shelf dark tint once into the cached strip so
                    // steady-state Mission Control skips a separate 1920x170 blended rect pass.
                    GL->blend(true);
                    GL->renderRect(ctx, CBox{0.0, 0.0, static_cast<double>(dstW), static_cast<double>(dstH)}, CHyprColor(0.08, 0.09, 0.13, 0.42), {.damage = &ctx.m_data.damage});
                    GL->disableScissor();
                }
                if (const auto dstTex = m_dstFB->getTexture())
                    dstTex->m_opaque = true;
                if (m_outSig)
                    *m_outSig = m_sig;
                if (m_outValid)
                    *m_outValid = true;
            }

            ctx.m_data.fbSize          = prevFbSize;
            ctx.m_data.damage          = prevDamage;
            ctx.m_data.clipBox         = prevClip;
            ctx.m_data.transformDamage = prevTransDmg;
            Render::renderer()->setProjectionType(ctx, prevProjType);
            ctx.m_data.renderModif = prevModif;
            GL->setViewport(0, 0, static_cast<GLsizei>(monitor->m_transformedSize.x), static_cast<GLsizei>(monitor->m_transformedSize.y));
            GL->blend(prevBlend);
            return {};
        }

        bool needsLiveBlur(Render::CRenderContext&) override {
            return false;
        }
        bool needsPrecomputeBlur(Render::CRenderContext&) override {
            return false;
        }
        bool undiscardable(Render::CRenderContext&) override {
            return true;
        }
        std::optional<CBox> boundingBox(Render::CRenderContext&) override {
            // Reads mainFB and writes only to its offscreen shelf FB; never modifies mainFB.
            return CBox{};
        }
        const char* passName() override {
            return "CShelfPreBlurPass";
        }
        ePassElementType type() override {
            return EK_CUSTOM;
        }

      private:
        SP<Render::IFramebuffer> m_dstFB;
        int                      m_shelfHPx = 0;
        uint64_t                 m_sig      = 0;
        uint64_t*                m_outSig   = nullptr;
        bool*                    m_outValid = nullptr;
    };
}

size_t CMissionControl::STextKeyHash::operator()(const STextKey& k) const noexcept {
    size_t h = std::hash<std::string>{}(k.text);
    h ^= std::hash<int>{}(k.fontPx) + 0x9e3779b9 + (h << 6) + (h >> 2);
    h ^= std::hash<uint32_t>{}(k.colorRgba) + 0x9e3779b9 + (h << 6) + (h >> 2);
    h ^= std::hash<int>{}(k.maxWidthPx) + 0x9e3779b9 + (h << 6) + (h >> 2);
    return h;
}

// Monitor-local bounds of the window plus main-window decorations (e.g. hyprdecor
// titlebars), excluding outer borders so hover outlines sit flush on the surface.
CBox CMissionControl::windowVisualBoxLocal(const PHLWINDOW& w, const PHLMONITOR& monitor) {
    CBox box = w->getWindowMainSurfaceBox();
    if (Render::decorationPositioner()) {
        for (const auto& wd : w->presentation().decorations()) {
            if (!wd || wd->getDecorationType() == DECORATION_BORDER || !(wd->getDecorationFlags() & DECORATION_PART_OF_MAIN_WINDOW))
                continue;
            const CBox deco = Render::decorationPositioner()->getWindowDecorationBox(wd.get());
            if (deco.w <= 0.0 || deco.h <= 0.0)
                continue;
            const double x1 = std::min(box.x, deco.x);
            const double y1 = std::min(box.y, deco.y);
            const double x2 = std::max(box.x + box.w, deco.x + deco.w);
            const double y2 = std::max(box.y + box.h, deco.y + deco.h);
            box             = {x1, y1, x2 - x1, y2 - y1};
        }
    }
    box.translate(-monitor->m_position);
    return box;
}

double CMissionControl::dockReserveLogical(const PHLMONITOR& monitor) const {
    if (!monitor)
        return 104.0;

    double reserve = 48.0;
    for (int layer : {ZWLR_LAYER_SHELL_V1_LAYER_TOP, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY}) {
        for (const auto& lsRef : monitor->m_layerSurfaceLayers[layer]) {
            const auto ls = lsRef.lock();
            if (!ls || !ls->mapped() || !isDockNamespace(ls->m_namespace))
                continue;
            // Dock keeps a tall transparent buffer for menus and clips its visible pill via input region.
            if (ls->wlSurface() && ls->wlSurface()->resource()) {
                const double pillH = ls->wlSurface()->resource()->m_current.input.getExtents().h;
                if (pillH > 10.0 && pillH < monitor->m_size.y * 0.25)
                    reserve = std::max(reserve, pillH + 24.0);
            }
        }
    }
    return std::clamp(reserve, 48.0, 128.0);
}

void CMissionControl::rebuildSpaces(const PHLMONITOR& monitor) {
    // Preserve allocated thumbnail FBOs across rebuilds/reopens to avoid Frame-1 allocs and redraws.
    for (const auto& sp : m_spaces) {
        if (!sp.workspace.expired() && sp.cacheFB && sp.cacheFB->isAllocated())
            m_spaceFBCache[sp.id] = {.fb = sp.cacheFB, .sig = sp.cacheSig, .valid = sp.cacheValid};
    }
    m_spaces.clear();
    if (!monitor)
        return;

    struct SRawSpace {
        PHLWORKSPACE ws;
        uint32_t     id;
    };
    std::vector<SRawSpace> raw;

    for (const auto& wsRef : State::Workspace::state()->workspaces()) {
        const auto ws = wsRef.lock();
        if (!ws || ws->type() != Workspace::eWorkspaceType::NORMAL || ws->m_monitor.lock() != monitor)
            continue;
        if (const auto nid = ws->numberedID(); nid.has_value())
            raw.push_back({ws, *nid});
    }

    if (monitor->m_activeWorkspace && monitor->m_activeWorkspace->type() == Workspace::eWorkspaceType::NORMAL) {
        const bool exists = std::ranges::any_of(raw, [&](const auto& s) { return s.ws == monitor->m_activeWorkspace; });
        if (!exists)
            raw.push_back({monitor->m_activeWorkspace, monitor->m_activeWorkspace->numberedID().value_or(1)});
    }

    std::ranges::sort(raw, [](const auto& a, const auto& b) { return a.id < b.id; });
    if (raw.empty())
        return;

    // Fit thumbnails cleanly inside the shelf without colliding with the far-right '+' card.
    const double aspect     = (monitor->m_size.x > 0 && monitor->m_size.y > 0) ? (monitor->m_size.x / monitor->m_size.y) : (16.0 / 9.0);
    const double sideMargin = ADD_WIDTH_HOVER + 24.0;
    const double availW     = std::max(120.0, monitor->m_size.x - sideMargin * 2.0);
    const double gapsW      = THUMB_SPACING * static_cast<double>(raw.size() - 1);
    const double maxThumbW  = std::max(64.0, (availW - gapsW) / static_cast<double>(raw.size()));

    const double thumbW = std::round(std::min(THUMB_MAX_HEIGHT * aspect, maxThumbW));
    const double thumbH = std::round(thumbW / aspect);
    const double thumbY = std::round(THUMB_TOP_MARGIN + (THUMB_MAX_HEIGHT - thumbH) * 0.5);
    const double totalW = thumbW * static_cast<double>(raw.size()) + gapsW;
    double       curX   = std::round((monitor->m_size.x - totalW) * 0.5);
    const bool   single = raw.size() <= 1;

    m_spaces.reserve(raw.size());
    for (const auto& r : raw) {
        SSpaceThumb thumb{
            .workspace = r.ws,
            .id        = r.id,
            .label     = single ? "Desktop" : std::format("Desktop {}", r.id),
            .box       = {curX, thumbY, thumbW, thumbH},
            .active    = (r.ws == monitor->m_activeWorkspace),
        };
        if (const auto it = m_spaceFBCache.find(r.id); it != m_spaceFBCache.end()) {
            thumb.cacheFB    = it->second.fb;
            thumb.cacheSig   = it->second.sig;
            thumb.cacheValid = it->second.valid;
        }
        m_spaces.push_back(std::move(thumb));
        curX += thumbW + THUMB_SPACING;
    }
}

void CMissionControl::recomputeWindowTargets(const PHLMONITOR& monitor) {
    if (!monitor || m_cards.empty())
        return;

    const double shelfH  = shelfHeightLogical(m_mode);
    const double bottomR = dockReserveLogical(monitor);
    const CBox   area    = {
        CANVAS_MARGIN_X,
        shelfH + CANVAS_MARGIN_TOP,
        std::max(120.0, monitor->m_size.x - CANVAS_MARGIN_X * 2.0),
        std::max(120.0, monitor->m_size.y - shelfH - CANVAS_MARGIN_TOP - bottomR),
    };

    std::vector<Overview::SExposeInput> inputs;
    inputs.reserve(m_cards.size());
    for (const auto& c : m_cards) {
        inputs.push_back({
            .width  = c.origBox.w,
            .height = c.origBox.h,
        });
    }

    const auto rects = Overview::computeExposeLayout(inputs, area, CANVAS_GAP, 0.90);
    for (size_t i = 0; i < m_cards.size() && i < rects.size(); ++i)
        m_cards[i].targetBox = rects[i];
}

CBox CMissionControl::cardCurrentBox(size_t idx, double progress) const {
    if (idx >= m_cards.size())
        return {};

    const auto&  card = m_cards[idx];
    const double t    = std::clamp(progress, 0.0, 1.08);
    CBox         box  = Overview::lerpBox(card.origBox, card.targetBox, t);

    if (m_dragging && m_dragCard == static_cast<int>(idx)) {
        const double shelfH    = shelfHeightLogical(m_mode);
        const double nearShelf = std::clamp(1.0 - (m_cursorLocal.y - shelfH * 0.5) / 220.0, 0.0, 1.0);
        const double dragScale = 0.68 - 0.30 * nearShelf;
        const double dw        = box.w * dragScale;
        const double dh        = box.h * dragScale;
        return {m_cursorLocal.x - dw * 0.5, m_cursorLocal.y - dh * 0.5, dw, dh};
    }

    if (progress > 0.5 && isCardHighlighted(idx))
        box.scaleFromCenter(1.022);

    return box;
}

CBox CMissionControl::addSpaceBox(const PHLMONITOR& monitor, double shelfOffsetY) const {
    if (!monitor)
        return {};
    const double w = m_hoveredAdd ? ADD_WIDTH_HOVER : ADD_WIDTH_IDLE;
    return {monitor->m_size.x - w, THUMB_TOP_MARGIN + shelfOffsetY, w + 6.0, THUMB_MAX_HEIGHT};
}

std::vector<size_t> CMissionControl::cardPaintOrder() const {
    const size_t        n = m_cards.size();
    std::vector<size_t> order(n);
    std::iota(order.begin(), order.end(), size_t{0});
    if (n <= 1)
        return order;

    const auto& allWindows  = Desktop::windowState()->windows();
    const auto  ws          = m_workspace.lock();
    const bool  hasFs       = ws && Fullscreen::controller()->hasFullscreen(ws);
    const bool  sharedStack = ws && !hasFs && Desktop::CWindowState::tiledAboveFloating(allWindows, ws);
    const auto  focused     = Desktop::focusState()->window();

    struct SStackKey {
        eStackBucket bucket = eStackBucket::OFF_WORKSPACE;
        size_t       zRank  = 0;
    };
    std::vector<SStackKey> keys(n);

    for (size_t i = 0; i < n; ++i) {
        const auto w  = m_cards[i].window.lock();
        const auto it = w ? std::ranges::find(allWindows, w) : allWindows.end();
        keys[i]       = {
            .bucket = cardStackBucket(w, ws, m_mode, hasFs, sharedStack, focused),
            .zRank  = static_cast<size_t>(std::distance(allWindows.begin(), it)),
        };
    }

    std::ranges::sort(order, [&keys](size_t a, size_t b) {
        if (keys[a].bucket != keys[b].bucket)
            return keys[a].bucket < keys[b].bucket;
        if (keys[a].zRank != keys[b].zRank)
            return keys[a].zRank < keys[b].zRank;
        return a < b;
    });
    return order;
}

void CMissionControl::rebuildCardPaintOrder() {
    m_cardOrder = cardPaintOrder();
}

void CMissionControl::damageCard(int idx) {
    if (!Render::renderer() || idx < 0 || static_cast<size_t>(idx) >= m_cards.size())
        return;
    const auto mon = m_monitor.lock();
    if (!mon)
        return;

    const double rawP = currentProgress();
    const auto&  card = m_cards[static_cast<size_t>(idx)];
    const double t    = std::clamp(rawP, 0.0, 1.08);
    CBox         box  = Overview::lerpBox(card.origBox, card.targetBox, t);
    box.scaleFromCenter(1.022);

    double padL = 24.0, padT = 24.0, padR = 24.0, padB = 24.0;
    if (const auto w = card.window.lock(); w && w->mapped() && !w->isHidden()) {
        const CBox fullBox = windowVisualBoxLocal(w, mon);
        if (fullBox.w >= 1.0 && fullBox.h >= 1.0) {
            const double s      = std::min(box.w / fullBox.w, box.h / fullBox.h);
            const CBox   fullBB = w->getFullWindowBoundingBox().translate(-mon->m_position);
            padL += std::max(0.0, fullBox.x - fullBB.x) * s;
            padT += std::max(0.0, fullBox.y - fullBB.y) * s;
            padR += std::max(0.0, (fullBB.x + fullBB.w) - (fullBox.x + fullBox.w)) * s;
            padB += std::max(0.0, (fullBB.y + fullBB.h) - (fullBox.y + fullBox.h)) * s;
        }
    }

    CBox dmg{std::floor(box.x - padL), std::floor(box.y - padT), std::ceil(box.w + padL + padR), std::ceil(box.h + padT + padB)};
    dmg = dmg.intersection({0.0, 0.0, mon->m_size.x, mon->m_size.y});
    if (dmg.empty())
        return;
    dmg.translate(mon->m_position);
    Render::renderer()->damageBox(dmg);
}

void CMissionControl::damageSpace(int idx) {
    if (!Render::renderer() || idx < 0 || static_cast<size_t>(idx) >= m_spaces.size())
        return;
    const auto mon = m_monitor.lock();
    if (!mon)
        return;

    const double shelfOffsetY = shelfOffsetLogical(std::clamp(currentProgress(), 0.0, 1.0));
    CBox         tb           = m_spaces[static_cast<size_t>(idx)].box;
    tb.y += shelfOffsetY;
    tb.scaleFromCenter(1.07);
    CBox dmg{std::floor(tb.x - 10.0), std::floor(tb.y - 10.0), std::ceil(tb.w + 20.0), std::ceil(tb.h + 40.0)};
    dmg = dmg.intersection({0.0, 0.0, mon->m_size.x, mon->m_size.y});
    if (dmg.empty())
        return;
    dmg.translate(mon->m_position);
    Render::renderer()->damageBox(dmg);
}

void CMissionControl::damageAddSpace() {
    if (!Render::renderer())
        return;
    const auto mon = m_monitor.lock();
    if (!mon)
        return;

    const double shelfOffsetY = shelfOffsetLogical(std::clamp(currentProgress(), 0.0, 1.0));
    CBox         dmg{std::floor(mon->m_size.x - ADD_WIDTH_HOVER - 8.0), std::floor(THUMB_TOP_MARGIN + shelfOffsetY - 8.0), std::ceil(ADD_WIDTH_HOVER + 16.0),
                     std::ceil(THUMB_MAX_HEIGHT + 16.0)};
    dmg = dmg.intersection({0.0, 0.0, mon->m_size.x, mon->m_size.y});
    if (dmg.empty())
        return;
    dmg.translate(mon->m_position);
    Render::renderer()->damageBox(dmg);
}

SP<Render::ITexture> CMissionControl::getCachedText(const std::string& text, int fontPx, const CHyprColor& color, int maxWidthPx) {
    if (text.empty() || fontPx <= 0)
        return nullptr;

    STextKey key{text, fontPx, packColorRgba(color), maxWidthPx};
    if (const auto it = m_textCache.find(key); it != m_textCache.end())
        return it->second;

    if (m_textCache.size() >= TEXT_CACHE_LIMIT)
        m_textCache.clear();

    auto tex = Render::renderer()->renderText(text, color, fontPx, false, "SF Pro Display", maxWidthPx, 500);
    if (tex)
        m_textCache.emplace(std::move(key), tex);
    return tex;
}

SP<Render::ITexture> CMissionControl::findWallpaperTexture(const PHLMONITOR& monitor) const {
    if (!monitor)
        return nullptr;

    for (const auto& lsRef : monitor->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND]) {
        const auto ls = lsRef.lock();
        if (!ls || !ls->mapped() || !ls->wlSurface() || !ls->wlSurface()->resource())
            continue;
        if (auto tex = ls->wlSurface()->resource()->m_current.texture; tex && tex->ok())
            return tex;
    }
    return nullptr;
}

void CMissionControl::renderCardHighlight(Render::CRenderContext& ctx, const PHLWINDOW& w, const SWindowCard& card, const CBox& borderPx, float cardScale, float monScale,
                                          double p) {
    const int                       borderSize       = 2;
    const auto                      roundingBase     = w->presentation().rounding() * cardScale;
    const float                     roundingPower    = w->presentation().roundingPower();
    const float                     correctionOffset = static_cast<float>(borderSize * (M_SQRT2 - 1.0) * std::max(2.0 - static_cast<double>(roundingPower), 0.0));
    const auto                      outerRound       = roundingBase.expanded(borderSize - correctionOffset) * monScale;

    CBorderPassElement::SBorderData border;
    border.box           = borderPx;
    border.grad1         = Config::CGradientValueData(ACCENT_HOVER.modifyA(0.92 * p));
    border.a             = static_cast<float>(p);
    border.round         = roundingBase * monScale;
    border.outerRound    = outerRound;
    border.roundingPower = roundingPower;
    border.borderSize    = borderSize;
    Render::renderer()->addPassElement(ctx, makeUnique<CBorderPassElement>(border));

    const int  fontPx    = std::max(10, static_cast<int>(std::lround(13.0 * monScale)));
    const int  targetW   = static_cast<int>(std::lround(card.targetBox.w * monScale - 36.0 * monScale));
    const int  maxTextPx = std::max(40, ((targetW + 15) / 16) * 16);
    const auto titleTex  = getCachedText(card.title, fontPx, CHyprColor(1.0, 1.0, 1.0, 0.96), maxTextPx);
    if (!titleTex)
        return;

    const double padX  = 12.0 * monScale;
    const double pillH = 28.0 * monScale;
    const double pillW = std::min(borderPx.w - 20.0 * monScale, titleTex->m_size.x + padX * 2.0);
    const CBox   pillBox{
        std::round(borderPx.x + (borderPx.w - pillW) * 0.5),
        std::round(borderPx.y + borderPx.h - pillH - 12.0 * monScale),
        std::round(pillW),
        std::round(pillH),
    };
    const int                   pillRound = static_cast<int>(std::lround(14.0 * monScale));

    CRectPassElement::SRectData pillBg;
    pillBg.box   = pillBox;
    pillBg.color = CHyprColor(0.08, 0.09, 0.12, 0.80 * p);
    pillBg.round = pillRound;
    Render::renderer()->addPassElement(ctx, makeUnique<CRectPassElement>(pillBg));

    CBorderPassElement::SBorderData pillRim;
    pillRim.box        = pillBox;
    pillRim.grad1      = Config::CGradientValueData(CHyprColor(1.0, 1.0, 1.0, 0.20 * p));
    pillRim.a          = static_cast<float>(p);
    pillRim.round      = pillRound;
    pillRim.borderSize = 1;
    Render::renderer()->addPassElement(ctx, makeUnique<CBorderPassElement>(pillRim));

    pushTextCentered(ctx, titleTex, pillBox, static_cast<float>(p));
}

std::optional<CMissionControl::SCardDrawnLayout> CMissionControl::cardDrawnLayout(size_t idx, double rawP, const PHLMONITOR& mon, const PHLWINDOW& w) const {
    const CBox curBox  = cardCurrentBox(idx, rawP);
    const CBox fullBox = windowVisualBoxLocal(w, mon);
    if (fullBox.w < 1.0 || fullBox.h < 1.0)
        return std::nullopt;

    const double s      = std::min(curBox.w / fullBox.w, curBox.h / fullBox.h);
    const double drawnW = fullBox.w * s;
    const double drawnH = fullBox.h * s;
    return SCardDrawnLayout{
        .fullBox  = fullBox,
        .drawnBox = CBox{curBox.x + (curBox.w - drawnW) * 0.5, curBox.y + (curBox.h - drawnH) * 0.5, drawnW, drawnH},
        .scale    = s,
    };
}

void CMissionControl::renderWindowCard(Render::CRenderContext& ctx, const PHLMONITOR& monitor, const Time::steady_tp& now, size_t idx, double rawP, double p) {
    const auto& card = m_cards[idx];
    const auto  w    = card.window.lock();
    if (!w || !w->mapped() || w->isHidden())
        return;

    const auto layout = cardDrawnLayout(idx, rawP, monitor, w);
    if (!layout)
        return;

    const float              monScale  = monitor->m_scale;
    const float              s         = static_cast<float>(layout->scale);
    const CBox               fullPx    = layout->fullBox.copy().scale(monScale).round();
    const Vector2D           dstPos    = (layout->drawnBox.pos() * monScale).round();
    const Vector2D           translate = dstPos - (fullPx.pos() * s);

    Render::SRenderModifData modif;
    modif.modifs.emplace_back(Render::SRenderModifData::RMOD_TYPE_SCALE, s);
    modif.modifs.emplace_back(Render::SRenderModifData::RMOD_TYPE_TRANSLATE, translate);
    Render::renderer()->addPassElement(ctx, makeUnique<CRendererHintsPassElement>(CRendererHintsPassElement::SData{modif}));

    Render::SWindowRenderPresentation pres;
    pres.workspaceAlpha = 1.F;
    pres.alpha          = (m_dragging && m_dragCard == static_cast<int>(idx)) ? 0.90F : 1.F;
    pres.fadeAlpha      = 1.F;
    pres.alphaVisible   = true;

    Render::renderer()->renderWindow(ctx, w, monitor, pres, now, true, Render::RENDER_PASS_MAIN);
    for (const auto& wd : w->presentation().decorations()) {
        if (wd && wd->getDecorationLayer() == DECORATION_LAYER_OVERLAY)
            wd->draw(ctx, monitor, pres.alpha, pres);
    }
    Render::renderer()->addPassElement(ctx, makeUnique<CRendererHintsPassElement>(CRendererHintsPassElement::SData{Render::SRenderModifData{}}));

    if (w->m_ruleApplicator && w->m_ruleApplicator->noScreenShare().valueOrDefault()) {
        const CBox cardBoxPx{
            std::floor(dstPos.x),
            std::floor(dstPos.y),
            std::max(1.0, std::ceil(fullPx.w * s)),
            std::max(1.0, std::ceil(fullPx.h * s)),
        };
        m_renderedRedactions.push_back({
            .boxPx         = cardBoxPx,
            .rounding      = w->presentation().rounding() * s * monScale,
            .roundingPower = w->presentation().roundingPower(),
            .rounded       = !Fullscreen::controller()->isFullscreen(w, Fullscreen::FSMODE_FULLSCREEN),
        });
    }

    if (!m_dragging && p > 0.35 && isCardHighlighted(idx)) {
        // Keep bottom/right inside the opaque crop region to avoid a 1px CSD GL_LINEAR fringe.
        const double scale    = s;
        const double edgeBias = 0.5 * std::max(0.0, 1.0 - scale);
        const double x2       = std::floor(dstPos.x + fullPx.w * scale + edgeBias);
        const double y2       = std::floor(dstPos.y + fullPx.h * scale + edgeBias);
        const CBox   borderPx{dstPos.x, dstPos.y, std::max(1.0, x2 - dstPos.x), std::max(1.0, y2 - dstPos.y)};
        renderCardHighlight(ctx, w, card, borderPx, s, monScale, p);
    }
}

void CMissionControl::renderSpaceThumb(Render::CRenderContext& ctx, const PHLMONITOR& monitor, size_t idx, const SP<Render::ITexture>& wallTex, double p, double shelfOffsetY) {
    auto&       sp       = m_spaces[idx];
    const float scale    = monitor->m_scale;
    const bool  hovered  = (m_hoveredSpace == static_cast<int>(idx));
    const bool  dropOver = (m_dragging && hovered);

    CBox        tbLogical = sp.box;
    tbLogical.y += shelfOffsetY;
    if (dropOver)
        tbLogical.scaleFromCenter(1.07);
    else if (hovered)
        tbLogical.scaleFromCenter(1.025);

    const CBox tbPx   = tbLogical.copy().scale(scale).round();
    const int  roundR = std::max(2, static_cast<int>(std::lround(5.0 * scale)));

    const auto ws           = sp.workspace.lock();
    const bool allowPrivate = ctx.shouldRenderContent(true);

    // Always collect redaction rects in monitor-local coordinates for screenshare masking.
    if (ws) {
        const double scaleX = tbPx.w / std::max(1.0, monitor->m_size.x);
        const double scaleY = tbPx.h / std::max(1.0, monitor->m_size.y);
        for (const auto& w : Desktop::windowState()->windows()) {
            if (!w || !w->mapped() || w->isHidden() || w->isMinimized() || w->m_workspace != ws)
                continue;
            if (!(w->m_ruleApplicator && w->m_ruleApplicator->noScreenShare().valueOrDefault()))
                continue;
            const auto wPos  = w->positionAnimation()->value() - monitor->m_position;
            const auto wSize = w->size(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
            if (wSize.x < 10.0 || wSize.y < 10.0)
                continue;
            const CBox winClip{std::round(tbPx.x + wPos.x * scaleX), std::round(tbPx.y + wPos.y * scaleY), std::max(6.0, std::round(wSize.x * scaleX)),
                               std::max(5.0, std::round(wSize.y * scaleY))};
            const CBox clampedClip = winClip.intersection(tbPx);
            if (!clampedClip.empty())
                m_renderedRedactions.push_back({.boxPx = clampedClip, .rounded = false});
        }
    }

    const auto GL       = Render::renderer()->glBackend();
    const int  baseW    = std::max(1, static_cast<int>(std::lround(sp.box.w * scale)));
    const int  baseH    = std::max(1, static_cast<int>(std::lround(sp.box.h * scale)));
    bool       useCache = false;

    if (GL && !ctx.readOnlyEffects()) {
        const Vector2D targetSize{static_cast<double>(baseW), static_cast<double>(baseH)};
        const bool     hasSizedFB = sp.cacheFB && sp.cacheFB->isAllocated() && sp.cacheFB->m_size == targetSize;
        const bool     animating  = m_progress && m_progress->isBeingAnimated();

        // Skip walking every window surface mid-animation when this thumbnail cache is already valid.
        bool     needsBake = !hasSizedFB || !sp.cacheValid;
        uint64_t sig       = sp.cacheSig;
        if (needsBake || !animating) {
            sig = 0x517cc1b727220a95ULL;
            mixHash(sig, wallTex ? wallTex->m_texID : 0ULL);
            mixHash(sig, wallTex ? wallTex->m_generation : 0ULL);
            mixHash(sig, allowPrivate ? 1ULL : 0ULL);
            if (ws) {
                for (const auto& w : Desktop::windowState()->windows()) {
                    if (!w || !w->mapped() || w->isHidden() || w->isMinimized() || w->m_workspace != ws)
                        continue;
                    if (!w->wlSurface() || !w->wlSurface()->resource())
                        continue;
                    const bool noScreenShare = w->m_ruleApplicator && w->m_ruleApplicator->noScreenShare().valueOrDefault();
                    if (noScreenShare && !allowPrivate)
                        continue;
                    const auto wPos  = w->positionAnimation()->value() - monitor->m_position;
                    const auto wSize = w->size(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
                    mixHash(sig, reinterpret_cast<uintptr_t>(w.get()));
                    mixHash(sig, static_cast<uint64_t>(std::lround(wPos.x)));
                    mixHash(sig, static_cast<uint64_t>(std::lround(wPos.y)));
                    mixHash(sig, static_cast<uint64_t>(std::lround(wSize.x)));
                    mixHash(sig, static_cast<uint64_t>(std::lround(wSize.y)));
                    w->wlSurface()->resource()->breadthfirst(
                        [&](SP<CWLSurfaceResource> s, const Vector2D&, void*) {
                            if (!s || !s->m_current.texture)
                                return;
                            mixHash(sig, s->commitSerial());
                            mixHash(sig, s->m_current.texture->m_texID);
                            mixHash(sig, s->m_current.texture->m_generation);
                        },
                        nullptr);
                }
            }
            if (!needsBake)
                needsBake = (sp.cacheSig != sig);
        }
        if (needsBake) {
            if (!sp.cacheFB)
                sp.cacheFB = makeShared<Render::GL::CGLFramebuffer>();
            if (!sp.cacheFB->isAllocated() || sp.cacheFB->m_size != targetSize)
                sp.cacheFB->alloc(baseW, baseH, DRM_FORMAT_ABGR8888);

            if (sp.cacheFB->isAllocated()) {
                const auto prevFbSize   = ctx.m_data.fbSize;
                const auto prevDamage   = ctx.m_data.damage;
                const auto prevClip     = ctx.m_data.clipBox;
                const auto prevTransDmg = ctx.m_data.transformDamage;
                const auto prevProjType = ctx.m_data.projectionType;
                const auto prevModif    = ctx.m_data.renderModif;
                const bool prevBlend    = GL->blendEnabled();
                {
                    auto guard                 = Render::renderer()->bindTempFB(ctx, sp.cacheFB);
                    ctx.m_data.fbSize          = targetSize;
                    ctx.m_data.projectionType  = Render::RPT_FB;
                    ctx.m_data.transformDamage = false;
                    ctx.m_data.clipBox         = {};
                    ctx.m_data.renderModif     = {};
                    ctx.m_data.damage          = CRegion{0, 0, baseW, baseH};
                    GL->setViewport(0, 0, baseW, baseH);
                    GL->disableScissor();

                    const CBox fullThumb{0.0, 0.0, static_cast<double>(baseW), static_cast<double>(baseH)};
                    GL->blend(false);
                    if (wallTex)
                        GL->renderTexture(ctx, wallTex, fullThumb, {.damage = &ctx.m_data.damage, .a = 1.0F});
                    else
                        GL->renderRect(ctx, fullThumb, CHyprColor(0.14, 0.17, 0.23, 0.92), {.damage = &ctx.m_data.damage});

                    GL->blend(true);
                    if (ws) {
                        const double scaleX = fullThumb.w / std::max(1.0, monitor->m_size.x);
                        const double scaleY = fullThumb.h / std::max(1.0, monitor->m_size.y);
                        for (const auto& w : Desktop::windowState()->windows()) {
                            if (!w || !w->mapped() || w->isHidden() || w->isMinimized() || w->m_workspace != ws)
                                continue;
                            if (!w->wlSurface() || !w->wlSurface()->resource())
                                continue;
                            const bool noScreenShare = w->m_ruleApplicator && w->m_ruleApplicator->noScreenShare().valueOrDefault();
                            if (noScreenShare && !allowPrivate)
                                continue;

                            const auto wPos  = w->positionAnimation()->value() - monitor->m_position;
                            const auto wSize = w->size(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
                            if (wSize.x < 10.0 || wSize.y < 10.0)
                                continue;

                            const CBox winClip{std::round(wPos.x * scaleX), std::round(wPos.y * scaleY), std::max(6.0, std::round(wSize.x * scaleX)),
                                               std::max(5.0, std::round(wSize.y * scaleY))};
                            const CBox clampedClip = winClip.intersection(fullThumb);
                            if (clampedClip.empty())
                                continue;

                            ctx.m_data.clipBox = clampedClip;
                            const auto geom    = w->backend().geometry().box;
                            const auto mainRes = w->wlSurface()->resource();
                            mainRes->breadthfirst(
                                [&](SP<CWLSurfaceResource> s, const Vector2D& offset, void*) {
                                    if (!s || !s->m_current.texture || !s->m_current.texture->ok())
                                        return;
                                    if (s->m_current.size.x < 1 || s->m_current.size.y < 1)
                                        return;

                                    const bool     isMain = (s == mainRes);
                                    const Vector2D sPos   = isMain ? wPos : (wPos + offset - geom.pos());
                                    const Vector2D sSize  = isMain ? wSize : s->m_current.size;
                                    const CBox     sBox{std::round(sPos.x * scaleX), std::round(sPos.y * scaleY), std::max(2.0, std::round(sSize.x * scaleX)),
                                                        std::max(2.0, std::round(sSize.y * scaleY))};
                                    GL->renderTexture(ctx, s->m_current.texture, sBox,
                                                      {.damage = &ctx.m_data.damage, .a = 1.0F, .round = std::max(1, static_cast<int>(std::lround(2.0 * scale)))});
                                },
                                nullptr);
                        }
                    }
                    GL->disableScissor();
                }
                ctx.m_data.fbSize          = prevFbSize;
                ctx.m_data.damage          = prevDamage;
                ctx.m_data.clipBox         = prevClip;
                ctx.m_data.transformDamage = prevTransDmg;
                ctx.m_data.projectionType  = prevProjType;
                ctx.m_data.renderModif     = prevModif;
                GL->blend(prevBlend);

                sp.cacheSig   = sig;
                sp.cacheValid = true;
            }
        }

        if (sp.cacheFB && sp.cacheFB->isAllocated() && sp.cacheFB->getTexture() && sp.cacheFB->getTexture()->ok()) {
            CTexPassElement::SRenderData ctd;
            ctd.tex   = sp.cacheFB->getTexture();
            ctd.box   = tbPx;
            ctd.a     = static_cast<float>(p);
            ctd.round = roundR;
            Render::renderer()->addPassElement(ctx, makeUnique<CTexPassElement>(std::move(ctd)));
            useCache = true;
        }
    }

    if (!useCache) {
        pushRoundedBackdrop(ctx, wallTex, tbPx, roundR, static_cast<float>(p), CHyprColor(0.14, 0.17, 0.23, 0.92));

        // Render miniature live windows inside this Space thumbnail (including multi-subsurface apps like Firefox).
        if (ws) {
            const double scaleX = tbPx.w / std::max(1.0, monitor->m_size.x);
            const double scaleY = tbPx.h / std::max(1.0, monitor->m_size.y);

            for (const auto& w : Desktop::windowState()->windows()) {
                if (!w || !w->mapped() || w->isHidden() || w->isMinimized() || w->m_workspace != ws)
                    continue;
                if (!w->wlSurface() || !w->wlSurface()->resource())
                    continue;

                const auto wPos  = w->positionAnimation()->value() - monitor->m_position;
                const auto wSize = w->size(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
                if (wSize.x < 10.0 || wSize.y < 10.0)
                    continue;

                const CBox winClip{
                    std::round(tbPx.x + wPos.x * scaleX),
                    std::round(tbPx.y + wPos.y * scaleY),
                    std::max(6.0, std::round(wSize.x * scaleX)),
                    std::max(5.0, std::round(wSize.y * scaleY)),
                };
                const CBox clampedClip = winClip.intersection(tbPx);
                if (clampedClip.empty())
                    continue;

                const bool noScreenShare = w->m_ruleApplicator && w->m_ruleApplicator->noScreenShare().valueOrDefault();
                if (noScreenShare && !allowPrivate)
                    continue;

                const auto geom    = w->backend().geometry().box;
                const auto mainRes = w->wlSurface()->resource();

                mainRes->breadthfirst(
                    [&](SP<CWLSurfaceResource> s, const Vector2D& offset, void*) {
                        if (!s || !s->m_current.texture || !s->m_current.texture->ok())
                            return;
                        if (s->m_current.size.x < 1 || s->m_current.size.y < 1)
                            return;

                        const bool                   isMain = (s == mainRes);
                        const Vector2D               sPos   = isMain ? wPos : (wPos + offset - geom.pos());
                        const Vector2D               sSize  = isMain ? wSize : s->m_current.size;

                        CTexPassElement::SRenderData mtd;
                        mtd.tex     = s->m_current.texture;
                        mtd.box     = {std::round(tbPx.x + sPos.x * scaleX), std::round(tbPx.y + sPos.y * scaleY), std::max(2.0, std::round(sSize.x * scaleX)),
                                       std::max(2.0, std::round(sSize.y * scaleY))};
                        mtd.clipBox = clampedClip;
                        mtd.a       = static_cast<float>(p);
                        mtd.round   = std::max(1, static_cast<int>(std::lround(2.0 * scale)));
                        Render::renderer()->addPassElement(ctx, makeUnique<CTexPassElement>(std::move(mtd)));
                    },
                    nullptr);
            }
        }
    }

    CBorderPassElement::SBorderData rim;
    rim.box   = tbPx;
    rim.round = roundR;
    rim.a     = static_cast<float>(p);
    if (dropOver) {
        rim.grad1      = Config::CGradientValueData(ACCENT_DROP);
        rim.borderSize = 3;
    } else if (sp.active) {
        rim.grad1      = Config::CGradientValueData(ACCENT_BLUE.modifyA(0.96));
        rim.borderSize = 2;
    } else if (hovered) {
        rim.grad1      = Config::CGradientValueData(CHyprColor(1.0, 1.0, 1.0, 0.78));
        rim.borderSize = 2;
    } else {
        rim.grad1      = Config::CGradientValueData(CHyprColor(1.0, 1.0, 1.0, 0.22));
        rim.borderSize = 1;
    }
    Render::renderer()->addPassElement(ctx, makeUnique<CBorderPassElement>(rim));

    const int labelFontPx = std::max(10, static_cast<int>(std::lround(12.0 * scale)));
    if (const auto lblTex = getCachedText(sp.label, labelFontPx, CHyprColor(1.0, 1.0, 1.0, sp.active ? 0.96 : 0.78)))
        pushTextCentered(ctx, lblTex, {tbPx.x, tbPx.y + tbPx.h + 6.0 * scale, tbPx.w, lblTex->m_size.y}, static_cast<float>(p));
}

void CMissionControl::renderAddSpaceCard(Render::CRenderContext& ctx, const PHLMONITOR& monitor, const SP<Render::ITexture>& wallTex, double p, double shelfOffsetY) {
    const float scale  = monitor->m_scale;
    const CBox  addPx  = addSpaceBox(monitor, shelfOffsetY).scale(scale).round();
    const int   addRnd = std::max(2, static_cast<int>(std::lround(5.0 * scale)));

    pushRoundedBackdrop(ctx, wallTex, addPx, addRnd, static_cast<float>(0.78 * p), CHyprColor(0.16, 0.20, 0.28, 0.85));

    CBorderPassElement::SBorderData addRim;
    addRim.box        = addPx;
    addRim.round      = addRnd;
    addRim.a          = static_cast<float>(p);
    addRim.grad1      = Config::CGradientValueData(m_hoveredAdd ? ACCENT_DROP.modifyA(0.95) : CHyprColor(1.0, 1.0, 1.0, 0.26));
    addRim.borderSize = m_hoveredAdd ? 2 : 1;
    Render::renderer()->addPassElement(ctx, makeUnique<CBorderPassElement>(addRim));

    const double badgeD = std::round(30.0 * scale);
    const CBox   badgePx{
        std::round(addPx.x + (addPx.w - 6.0 * scale - badgeD) * 0.5),
        std::round(addPx.y + (addPx.h - badgeD) * 0.5),
        badgeD,
        badgeD,
    };

    CRectPassElement::SRectData badgeBg;
    badgeBg.box   = badgePx;
    badgeBg.color = ACCENT_BLUE.modifyA((m_hoveredAdd ? 0.92 : 0.72) * p);
    badgeBg.round = static_cast<int>(std::lround(badgeD * 0.5));
    Render::renderer()->addPassElement(ctx, makeUnique<CRectPassElement>(badgeBg));

    const int plusPx = std::max(14, static_cast<int>(std::lround(20.0 * scale)));
    pushTextCentered(ctx, getCachedText("+", plusPx, CHyprColor(1.0, 1.0, 1.0, 0.98)), badgePx, static_cast<float>(p), -1.0 * scale);
}

void CMissionControl::renderTopShelf(Render::CRenderContext& ctx, const PHLMONITOR& monitor, double p, double shelfOffsetY) {
    if (p <= 0.005)
        return;

    const float  scale          = monitor->m_scale;
    const double shelfH         = shelfHeightLogical(m_mode);
    const double shelfHPx       = std::round(shelfH * scale);
    const CBox   shelfFullPx    = {0.0, 0.0, monitor->m_transformedSize.x, shelfHPx};
    const CBox   shelfPx        = {0.0, std::round(shelfOffsetY * scale), monitor->m_transformedSize.x, shelfHPx};
    const CBox   visibleShelfPx = shelfPx.intersection(shelfFullPx);

    static auto  PBLUR          = CConfigValue<Config::BOOL>("decoration:blur:enabled");
    bool         drewBakedShelf = false;
    if (*PBLUR && !visibleShelfPx.empty() && m_shelfBlurCache.fb && m_shelfBlurCache.fb->isAllocated() && m_shelfBlurCache.fb->getTexture() &&
        m_shelfBlurCache.fb->getTexture()->ok()) {
        CTexPassElement::SRenderData btd;
        btd.tex     = m_shelfBlurCache.fb->getTexture();
        btd.box     = shelfFullPx;
        btd.clipBox = visibleShelfPx;
        btd.a       = static_cast<float>(p);
        Render::renderer()->addPassElement(ctx, makeUnique<CTexPassElement>(std::move(btd)));
        drewBakedShelf = true;
    }

    if (!drewBakedShelf) {
        CRectPassElement::SRectData shelfBg;
        shelfBg.box   = shelfPx;
        shelfBg.color = CHyprColor(0.08, 0.09, 0.13, 0.42 * p);
        Render::renderer()->addPassElement(ctx, makeUnique<CRectPassElement>(shelfBg));
    }

    const double                hairlineH = std::max(1.0, std::round(static_cast<double>(scale)));
    CRectPassElement::SRectData hairline;
    hairline.box   = {0.0, shelfPx.y + shelfPx.h - hairlineH, monitor->m_transformedSize.x, hairlineH};
    hairline.color = CHyprColor(1.0, 1.0, 1.0, 0.18 * p);
    Render::renderer()->addPassElement(ctx, makeUnique<CRectPassElement>(hairline));

    if (m_mode == eMode::MISSION) {
        const auto wallTex = findWallpaperTexture(monitor);
        for (size_t i = 0; i < m_spaces.size(); ++i)
            renderSpaceThumb(ctx, monitor, i, wallTex, p, shelfOffsetY);
        renderAddSpaceCard(ctx, monitor, wallTex, p, shelfOffsetY);
    } else {
        const std::string hdr    = m_exposeAppLabel.empty() ? "App Exposé" : m_exposeAppLabel;
        const int         fontPx = std::max(12, static_cast<int>(std::lround(16.0 * scale)));
        pushTextCentered(ctx, getCachedText(hdr, fontPx, CHyprColor(1.0, 1.0, 1.0, 0.95)), shelfPx, static_cast<float>(p));
    }
}

void CMissionControl::renderTopLayers(Render::CRenderContext& ctx, const PHLMONITOR& monitor, const Time::steady_tp& now) {
    for (int layer : {ZWLR_LAYER_SHELL_V1_LAYER_TOP, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY}) {
        for (const auto& lsRef : monitor->m_layerSurfaceLayers[layer]) {
            const auto ls = lsRef.lock();
            if (!ls || isShellBarNamespace(ls->m_namespace))
                continue;
            Render::renderer()->renderLayer(ctx, ls, monitor, now);
        }
    }

    for (const auto& lsl : monitor->m_layerSurfaceLayers) {
        for (const auto& lsRef : lsl) {
            const auto ls = lsRef.lock();
            if (!ls || isShellBarNamespace(ls->m_namespace))
                continue;
            Render::renderer()->renderLayer(ctx, ls, monitor, now, true);
        }
    }
}

bool CMissionControl::hasRenderedFrame(const PHLMONITOR& monitor) const {
    return monitor && m_renderedMonitor.lock() == monitor;
}

const std::vector<CMissionControl::SRedactionRect>& CMissionControl::renderedRedactions() const {
    return m_renderedRedactions;
}

void CMissionControl::clearRenderedFrame(const PHLMONITOR& monitor) {
    if (!monitor || m_renderedMonitor.lock() == monitor) {
        m_renderedMonitor.reset();
        m_renderedRedactions.clear();
    }
}

void CMissionControl::render(Render::CRenderContext& ctx, const PHLMONITOR& monitor, const Time::steady_tp& now) {
    if (!monitor)
        return;

    m_renderedMonitor = monitor;
    m_renderedRedactions.clear();

    const double rawP         = currentProgress();
    const double p            = std::clamp(rawP, 0.0, 1.0);
    const float  scale        = monitor->m_scale;
    const double shelfOffsetY = shelfOffsetLogical(p);

    // CRenderPass::render() runs at endRender(); keep simplification off for the frame so
    // renderModif-transformed windows are never culled or occluded by their desktop bounds.
    ctx.m_data.noSimplify = true;

    Render::renderer()->renderMonitorBackground(ctx, monitor, now, nullptr, Render::eSceneMode::MONITOR);
    Event::bus()->m_events.render.stage.emit({RENDER_POST_WALLPAPER, monitor, ctx});

    for (const auto& lsRef : monitor->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM])
        Render::renderer()->renderLayer(ctx, lsRef.lock(), monitor, now);

    static auto PBLUR        = CConfigValue<Config::BOOL>("decoration:blur:enabled");
    static auto PBLURSIZE    = CConfigValue<Config::INTEGER>("decoration:blur:size");
    static auto PBLURPASSES  = CConfigValue<Config::INTEGER>("decoration:blur:passes");
    static auto PBLURVARIANT = CConfigValue<Config::INTEGER>("decoration:blur:variant");
    if (*PBLUR && p > 0.005 && !ctx.readOnlyEffects() && Render::renderer()->glBackend()) {
        const int    shelfHPx = std::clamp(static_cast<int>(std::lround(shelfHeightLogical(m_mode) * scale)), 1, static_cast<int>(monitor->m_transformedSize.y));
        const double monW     = monitor->m_transformedSize.x;
        const double ds       = monW > 1280.0 ? (1280.0 / monW) : 1.0;
        const int    stripW   = std::max(1, static_cast<int>(std::lround(monW * ds)));
        const int    stripH   = std::max(1, static_cast<int>(std::lround(shelfHPx * ds)));

        uint64_t     shelfSig = 0x243f6a8885a308d3ULL;
        mixHash(shelfSig, reinterpret_cast<uintptr_t>(monitor.get()));
        mixHash(shelfSig, static_cast<uint64_t>(monitor->m_transformedSize.x));
        mixHash(shelfSig, static_cast<uint64_t>(monitor->m_transformedSize.y));
        mixHash(shelfSig, static_cast<uint64_t>(shelfHPx));
        mixHash(shelfSig, static_cast<uint64_t>(*PBLURSIZE));
        mixHash(shelfSig, static_cast<uint64_t>(*PBLURPASSES));
        mixHash(shelfSig, static_cast<uint64_t>(*PBLURVARIANT));
        if (const auto wallTex = findWallpaperTexture(monitor)) {
            mixHash(shelfSig, wallTex->m_texID);
            mixHash(shelfSig, wallTex->m_generation);
        }
        for (const auto& lsRef : monitor->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM]) {
            const auto ls = lsRef.lock();
            if (!ls || !ls->mapped() || !ls->wlSurface() || !ls->wlSurface()->resource())
                continue;
            const auto res = ls->wlSurface()->resource();
            mixHash(shelfSig, res->commitSerial());
            if (res->m_current.texture) {
                mixHash(shelfSig, res->m_current.texture->m_texID);
                mixHash(shelfSig, res->m_current.texture->m_generation);
            }
        }

        const Vector2D stripSize{static_cast<double>(stripW), static_cast<double>(stripH)};
        const bool     sameMon   = m_shelfBlurCache.monitor.lock() == monitor;
        const bool     hasFB     = m_shelfBlurCache.fb && m_shelfBlurCache.fb->isAllocated() && m_shelfBlurCache.fb->m_size == stripSize;
        const bool     needsBake = !sameMon || !hasFB || !m_shelfBlurCache.valid || m_shelfBlurCache.sig != shelfSig;
        if (needsBake) {
            // Only bake when mainFB has cleanly repainted the full top strip + blur halo;
            // on partial-damage frames, damage the strip so the next frame bakes from clean backdrop.
            const CBox cleanStrip{0.0, 0.0, monW, static_cast<double>(std::min(static_cast<int>(monitor->m_transformedSize.y), shelfHPx + 48))};
            const bool stripRepainted = CRegion{cleanStrip}.subtract(ctx.m_data.damage).empty();
            if (!stripRepainted) {
                monitor->addDamage(cleanStrip);
            } else {
                if (!m_shelfBlurCache.fb)
                    m_shelfBlurCache.fb = makeShared<Render::GL::CGLFramebuffer>();
                if (!m_shelfBlurCache.fb->isAllocated() || m_shelfBlurCache.fb->m_size != stripSize)
                    m_shelfBlurCache.fb->alloc(stripW, stripH, DRM_FORMAT_ABGR8888);
                m_shelfBlurCache.monitor = monitor;
                m_shelfBlurCache.valid   = false;
                if (m_shelfBlurCache.fb->isAllocated())
                    Render::renderer()->addPassElement(ctx, makeUnique<CShelfPreBlurPass>(m_shelfBlurCache.fb, shelfHPx, shelfSig, &m_shelfBlurCache.sig, &m_shelfBlurCache.valid));
            }
        }
    }

    if (m_mode == eMode::EXPOSE && p > 0.01) {
        CRectPassElement::SRectData scrim;
        scrim.box   = {0.0, 0.0, monitor->m_transformedSize.x, monitor->m_transformedSize.y};
        scrim.color = CHyprColor(0.0, 0.0, 0.0, 0.22 * p);
        Render::renderer()->addPassElement(ctx, makeUnique<CRectPassElement>(scrim));
    }

    const bool liftActive = p > 0.5;
    int        topCard    = -1;
    for (const size_t i : m_cardOrder) {
        if (m_dragging && m_dragCard == static_cast<int>(i))
            continue;
        if (liftActive && isCardHighlighted(i)) {
            topCard = static_cast<int>(i);
            continue;
        }
        renderWindowCard(ctx, monitor, now, i, rawP, p);
    }
    if (topCard >= 0)
        renderWindowCard(ctx, monitor, now, static_cast<size_t>(topCard), rawP, p);

    if (m_cards.empty() && p > 0.15) {
        const std::string emptyMsg = (m_mode == eMode::MISSION) ? "No Open Windows" : "No Windows for This App";
        const int         fontPx   = std::max(12, static_cast<int>(std::lround(16.0 * scale)));
        const double      topPx    = shelfHeightLogical(m_mode) * scale;
        const double      botPx    = dockReserveLogical(monitor) * scale;
        pushTextCentered(ctx, getCachedText(emptyMsg, fontPx, CHyprColor(1.0, 1.0, 1.0, 0.88)),
                         {0.0, topPx, monitor->m_transformedSize.x, std::max(1.0, monitor->m_transformedSize.y - topPx - botPx)}, static_cast<float>(p));
    }

    renderTopShelf(ctx, monitor, p, shelfOffsetY);

    if (m_dragging && m_dragCard >= 0 && m_dragCard < static_cast<int>(m_cards.size()))
        renderWindowCard(ctx, monitor, now, static_cast<size_t>(m_dragCard), rawP, p);

    Event::bus()->m_events.render.stage.emit({RENDER_POST_WINDOWS, monitor, ctx});
    renderTopLayers(ctx, monitor, now);
}
