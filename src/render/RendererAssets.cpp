#include "Renderer.hpp"
#include "../output/Damage.hpp"
#include "RendererInternal.hpp"
#include "../Compositor.hpp"
#include "../helpers/math/Math.hpp"
#include <algorithm>
#include <aquamarine/backend/DRM.hpp>
#include <aquamarine/output/Output.hpp>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <drm_mode.h>
#include <filesystem>
#include "../config/ConfigValue.hpp"
#include "../config/ConfigManager.hpp"
#include "../eventLoop/EventLoopManager.hpp"
#include "../fullscreen/FullscreenController.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../desktop/view/window/WindowEffectsController.hpp"
#include "../desktop/view/window/WindowPresentation.hpp"
#include "../desktop/view/LayerSurface.hpp"
#include "../desktop/state/FadingOutState.hpp"
#include "../protocols/SessionLock.hpp"
#include "../protocols/LayerShell.hpp"
#include "../protocols/core/Compositor.hpp"
#include "../layout/algorithm/Algorithm.hpp"
#include "../layout/algorithm/FloatingAlgorithm.hpp"
#include "../layout/space/Space.hpp"
#include "../i18n/Engine.hpp"
#include "../desktop/DesktopTypes.hpp"
#include "../helpers/MainLoopExecutor.hpp"
#include "../output/Monitor.hpp"
#include "../state/MonitorState.hpp"
#include "macros.hpp"
#include "pass/TexPassElement.hpp"
#include "pass/ClearPassElement.hpp"
#include "pass/RectPassElement.hpp"
#include "SceneResources.hpp"
#include "../debug/log/Logger.hpp"
#include "AsyncResourceGatherer.hpp"
#include "ElementRenderer.hpp"
#include "Framebuffer.hpp"
#include "gl/GLFramebuffer.hpp"
#include "OpenGL.hpp"
#include "Texture.hpp"
#include "../protocols/types/SurfaceState.hpp"
#include "types.hpp"
#include <hyprgraphics/color/Color.hpp>
#include <hyprutils/math/Mat3x3.hpp>
#include <hyprutils/math/Region.hpp>
#include <hyprutils/math/Vector2D.hpp>
#include <hyprutils/memory/SharedPtr.hpp>
#include <hyprutils/memory/UniquePtr.hpp>
#include <optional>
#include <pango/pangocairo.h>
#include <type_traits>
#include <unordered_map>

#include <random>
using namespace Hyprutils::OS;
using namespace Desktop::View;
using namespace Render;


static bool hasOpaqueBackgroundLayer(PHLMONITOR pMonitor) {
    if (!pMonitor || pMonitor->m_size.x <= 0 || pMonitor->m_size.y <= 0)
        return false;
    const CBox monLocal = {{}, pMonitor->m_size};
    for (auto const& lsRef : pMonitor->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND]) {
        auto ls = lsRef.lock();
        if (!ls || !ls->mapped() || ls->alpha().value() < 0.99F)
            continue;
        const auto hlSurf = ls->wlSurface();
        const auto surf   = hlSurf ? hlSurf->resource() : nullptr;
        if (!surf || !surf->m_current.texture)
            continue;
        if (hlSurf->m_alphaModifier < 0.99F || hlSurf->m_overallOpacity < 0.99F)
            continue;

        const CBox geom = ls->m_geometry;
        if (geom.x > 1.0 || geom.y > 1.0 || geom.x + geom.w < monLocal.w - 1.0 || geom.y + geom.h < monLocal.h - 1.0)
            continue;

        if (surf->m_current.texture->m_opaque)
            return true;

        if (!surf->m_current.opaque.empty() && surf->m_current.size.x > 0 && surf->m_current.size.y > 0) {
            const CBox monInSurf = monLocal.copy().translate(-geom.pos());
            if (CRegion{monInSurf}.subtract(surf->m_current.opaque).empty())
                return true;
        }
    }
    return false;
}

SP<ITexture> IHyprRenderer::getBackground(CRenderContext& ctx, PHLMONITOR pMonitor) {

    if (m_backgroundResourceFailed)
        return nullptr;

    if (m_seamlessWallpaper && m_seamlessBgReleased)
        return nullptr;

    if (!m_backgroundResource) {
        // queue the asset to be created
        requestBackgroundResource();
        if (!m_seamlessWallpaper || !m_backgroundResource)
            return nullptr;
    }

    if (m_seamlessWallpaper && !m_backgroundResource->m_ready) {
        if (!m_seamlessBgTimedOut) {
            constexpr auto SEAMLESS_BG_TIMEOUT = std::chrono::milliseconds(500);
            if (auto waitState = m_backgroundWaitState) {
                std::unique_lock lk(waitState->mutex);
                waitState->cv.wait_for(lk, SEAMLESS_BG_TIMEOUT, [&] { return waitState->done || m_backgroundResource->m_ready.load(); });
            }
            if (!m_backgroundResource->m_ready) {
                m_seamlessBgTimedOut = true;
                LOG(Log::WARN, "Seamless wallpaper decode timed out after {}ms; continuing Frame 1 without blocking", SEAMLESS_BG_TIMEOUT.count());
                return nullptr;
            }
        } else {
            return nullptr;
        }
    }

    if (!m_backgroundResource->m_ready || !m_backgroundResource->m_asset.cairoSurface) {
        if (m_seamlessWallpaper)
            m_backgroundResourceFailed = true;
        return nullptr;
    }

    LOG(Log::DEBUG, "Creating a texture for BGTex");
    SP<ITexture> backgroundTexture = createTexture(m_backgroundResource->m_asset.cairoSurface->cairo());

    if (!backgroundTexture || !backgroundTexture->ok())
        return nullptr;

    LOG(Log::DEBUG, "BGTex created for monitor {}", pMonitor->m_name);

    const int monW  = (int)std::round(pMonitor->m_transformedSize.x);
    const int monH  = (int)std::round(pMonitor->m_transformedSize.y);
    const int origW = backgroundTexture->m_size.x;
    const int origH = backgroundTexture->m_size.y;

    if (monW > 0 && monH > 0) {
        const double scaleX = (double)monW / origW;
        const double scaleY = (double)monH / origH;
        const double scale  = std::max(scaleX, scaleY);

        // scale the background if it's larger than the monitor
        if (scale < 1.0) {
            auto fb = createFB("BGTex scale");
            fb->alloc(monW, monH);

            GL::CFramebufferBindingGuard bindings{glBackend()};
            auto                         state = ctx.saveDrawState();
            bindFB(ctx, fb);

            ctx.m_data.fbSize = Vector2D{monW, monH};
            setProjectionType(ctx, RPT_EXPORT);
            ctx.m_data.transformDamage = false;
            setViewport(0, 0, monW, monH);

            draw(ctx, CClearPassElement::SClearData{{0.F, 0.F, 0.F, 0.F}});

            const double texW = origW * scale;
            const double texH = origH * scale;
            const double offX = (monW - texW) / 2.0;
            const double offY = (monH - texH) / 2.0;

            CRegion      fullDamage = {0, 0, monW, monH};
            draw(ctx, CTexPassElement::SRenderData{.tex = backgroundTexture, .box = CBox{offX, offY, texW, texH}, .damage = fullDamage}, fullDamage);

            backgroundTexture = fb->getTexture();

            LOG(Log::INFO, "BGTex scaled from {}x{} to {}x{} for monitor {}", origW, origH, monW, monH, pMonitor->m_name);
        }
    }

    // clear the resource after we're done using it (keep alive during seamless startup so secondary monitors share the decode)
    if (!m_seamlessWallpaper)
        EventLoop::mgr()->doLater([this] { m_backgroundResource.reset(); });

    if (m_seamlessWallpaper) {
        // Present the handed-over greeter wallpaper immediately at full opacity on frame 1.
        pMonitor->m_backgroundOpacity->setValueAndWarp(1.F);
    } else {
        // set the animation to start for fading this background in nicely
        pMonitor->m_backgroundOpacity->setValueAndWarp(0.F);
        *pMonitor->m_backgroundOpacity = 1.F;
    }

    return backgroundTexture;
}

void IHyprRenderer::renderBackground(CRenderContext& ctx, PHLMONITOR pMonitor) {
    static auto PRENDERTEX       = CConfigValue<Config::BOOL>("misc:disable_hyprland_logo");
    static auto PBACKGROUNDCOLOR = CConfigValue<Config::INTEGER>("misc:background_color");
    static auto PNOSPLASH        = CConfigValue<Config::BOOL>("misc:disable_splash_rendering");

    if (m_seamlessWallpaper && hasOpaqueBackgroundLayer(pMonitor)) {
        if (pMonitor->m_background)
            pMonitor->m_background.reset();
        bool allCovered = true;
        for (auto const& m : State::monitorState()->monitors()) {
            if (!m || !m->m_enabled)
                continue;
            if (!hasOpaqueBackgroundLayer(m)) {
                allCovered = false;
                break;
            }
        }
        if (allCovered) {
            Render::Detail::cancelLoopTimer(m_seamlessBgReleaseTimer);
            m_seamlessWallpaper = false;
            m_seamlessWallpaperPath.clear();
            m_backgroundResource.reset();
        }
    }

    const bool USE_BG_TEX = !*PRENDERTEX || (m_seamlessWallpaper && !hasOpaqueBackgroundLayer(pMonitor));

    if (!USE_BG_TEX || pMonitor->m_backgroundOpacity->isBeingAnimated())
        addPassElement(ctx, makeUnique<CClearPassElement>(CClearPassElement::SClearData{CHyprColor(*PBACKGROUNDCOLOR)}));

    if (USE_BG_TEX) {
        static auto PBACKGROUNDCOLOR = CConfigValue<Config::INTEGER>("misc:background_color");

        if (!pMonitor->m_background)
            pMonitor->m_background = getBackground(ctx, pMonitor);

        if (!pMonitor->m_background)
            addPassElement(ctx, makeUnique<CClearPassElement>(CClearPassElement::SClearData{CHyprColor(*PBACKGROUNDCOLOR)}));
        else {
            CTexPassElement::SRenderData data;
            const double                 MONRATIO = pMonitor->m_transformedSize.x / pMonitor->m_transformedSize.y;
            const double                 WPRATIO  = pMonitor->m_background->m_size.x / pMonitor->m_background->m_size.y;
            Vector2D                     origin;
            double                       scale = 1.0;

            if (MONRATIO > WPRATIO) {
                scale    = pMonitor->m_transformedSize.x / pMonitor->m_background->m_size.x;
                origin.y = (pMonitor->m_transformedSize.y - pMonitor->m_background->m_size.y * scale) / 2.0;
            } else {
                scale    = pMonitor->m_transformedSize.y / pMonitor->m_background->m_size.y;
                origin.x = (pMonitor->m_transformedSize.x - pMonitor->m_background->m_size.x * scale) / 2.0;
            }

            if (MONRATIO != WPRATIO)
                addPassElement(ctx, makeUnique<CClearPassElement>(CClearPassElement::SClearData{CHyprColor(*PBACKGROUNDCOLOR)}));

            data.box = {origin, pMonitor->m_background->m_size * scale};
            data.a   = pMonitor->m_backgroundOpacity->value();
            data.tex = pMonitor->m_background;
            addPassElement(ctx, makeUnique<CTexPassElement>(std::move(data)));
        }
    }

    if (!*PNOSPLASH) {
        auto monitorSize = pMonitor->m_transformedSize;
        if (!pMonitor->m_splash)
            pMonitor->m_splash = renderSplash([this, pMonitor](auto width, auto height, const auto DATA) { return createTexture(width, height, DATA); }, monitorSize.y / 76,
                                              monitorSize.x, monitorSize.y);

        if (pMonitor->m_splash) {
            CTexPassElement::SRenderData data;
            data.box = {{(monitorSize.x - pMonitor->m_splash->m_size.x) / 2.0, monitorSize.y * 0.98 - pMonitor->m_splash->m_size.y}, pMonitor->m_splash->m_size};
            data.tex = pMonitor->m_splash;
            addPassElement(ctx, makeUnique<CTexPassElement>(std::move(data)));
        }
    }
}

void IHyprRenderer::requestBackgroundResource() {
    if (m_backgroundResource)
        return;

    std::string texPath;

    if (m_seamlessWallpaper && !m_seamlessWallpaperPath.empty()) {
        texPath = m_seamlessWallpaperPath;
    } else {
        static auto PNOWALLPAPER    = CConfigValue<Config::BOOL>("misc:disable_hyprland_logo");
        static auto PFORCEWALLPAPER = CConfigValue<Config::INTEGER>("misc:force_default_wallpaper");

        const auto  FORCEWALLPAPER = std::clamp(*PFORCEWALLPAPER, sc<int64_t>(-1), sc<int64_t>(2));

        if (*PNOWALLPAPER)
            return;

        static bool        once        = true;
        static std::string defaultPath = "wall";

        if (once) {
            // get the adequate tex
            if (FORCEWALLPAPER == -1) {
                std::mt19937_64                 engine(time(nullptr));
                std::uniform_int_distribution<> distribution(0, 2);

                defaultPath += std::to_string(distribution(engine));
            } else
                defaultPath += std::to_string(std::clamp(*PFORCEWALLPAPER, sc<int64_t>(0), sc<int64_t>(2)));

            defaultPath += ".png";

            defaultPath = resolveAssetPath(defaultPath);

            once = false;
        }

        texPath = defaultPath;
    }

    if (texPath.empty()) {
        m_backgroundResourceFailed = true;
        return;
    }

    m_backgroundResource  = makeAtomicShared<Hyprgraphics::CImageResource>(texPath);
    m_backgroundWaitState = makeShared<SBackgroundWaitState>();
    auto waitState        = m_backgroundWaitState;

    // doesn't have to be ASP as it's passed
    SP<CMainLoopExecutor> executor = makeShared<CMainLoopExecutor>([this] {
        for (const auto& m : State::monitorState()->monitors()) {
            Monitor::Damage::monitor(m);
        }
    });

    m_backgroundResource->m_events.finished.listenStatic([executor, waitState] {
        // this is in the worker thread.
        {
            std::scoped_lock lk(waitState->mutex);
            waitState->done = true;
        }
        waitState->cv.notify_all();
        executor->signal();
    });

    Render::asyncResourceGatherer()->enqueue(m_backgroundResource);
}

std::string IHyprRenderer::resolveAssetPath(const std::string& filename) {
    std::string fullPath;
    for (auto& e : ASSET_PATHS) {
        std::string     p = std::format("{}/hypr/{}", e, filename);
        std::error_code ec;
        if (std::filesystem::exists(p, ec)) {
            fullPath = p;
            break;
        } else
            LOG(Log::DEBUG, "resolveAssetPath: looking at {} unsuccessful: ec {}", filename, ec.message());
    }

    if (fullPath.empty()) {
        m_failedAssetsNo++;
        LOG(Log::ERR, "resolveAssetPath: looking for {} failed (no provider found)", filename);
        return "";
    }

    return fullPath;
}

SP<ITexture> IHyprRenderer::loadAsset(const std::string& filename) {

    const std::string fullPath = resolveAssetPath(filename);

    if (fullPath.empty())
        return m_missingAssetTexture;

    const auto CAIROSURFACE = cairo_image_surface_create_from_png(fullPath.c_str());

    if (!CAIROSURFACE) {
        m_failedAssetsNo++;
        LOG(Log::ERR, "loadAsset: failed to load {} (corrupt / inaccessible / not png)", fullPath);
        return m_missingAssetTexture;
    }

    auto tex = createTexture(CAIROSURFACE);

    cairo_surface_destroy(CAIROSURFACE);

    return tex;
}

SP<ITexture> IHyprRenderer::getBlurTexture(PHLMONITORREF pMonitor) {
    return pMonitor->resources()->m_blurFB->getTexture();
}

SP<ITexture> IHyprRenderer::getBlurTexture(CRenderContext& ctx) {
    if (ctx.sceneResources())
        return ctx.sceneResources()->blurTexture();
    return ctx.m_data.pMonitor ? getBlurTexture(ctx.m_data.pMonitor) : nullptr;
}

SP<IFramebuffer> IHyprRenderer::getWorkBuffer(CRenderContext& ctx, std::optional<Vector2D> size) {
    const auto resources = ctx.m_data.pMonitor->resources();
    if (ctx.sceneResources() && ctx.sceneResources()->bufferDescription()) {
        const auto& description = *ctx.sceneResources()->bufferDescription();
        return ctx.sceneResources()->prepareWorkBuffer(resources->getUnusedWorkBuffer(description.format, description.imageDescription, size));
    }

    auto framebuffer = size ? resources->getUnusedWorkBuffer(*size) : resources->getUnusedWorkBuffer();
    return ctx.sceneResources() ? ctx.sceneResources()->prepareWorkBuffer(std::move(framebuffer)) : framebuffer;
}

bool IHyprRenderer::floatingWindowHasBackdropOnly(const PHLMONITOR& pMonitor, const PHLWINDOW& pWindow) {
    if (!pMonitor || !pWindow || !pWindow->isFloating())
        return false;

    const auto PWORKSPACE = pWindow->presentation().workspace();
    if (!PWORKSPACE || PWORKSPACE != pMonitor->m_activeWorkspace || pWindow->presentation().onSpecialWorkspace())
        return false;

    if ((pWindow->m_state & WINDOW_STATE_PINNED) || pWindow->presentation().movingFromMonitor() || Fullscreen::controller()->getPresentedFullscreenWindow(PWORKSPACE))
        return false;

    if (pWindow->m_ruleApplicator->dimAround().valueOrDefault())
        return false;

    if (PWORKSPACE->m_renderOffset->isBeingAnimated() || PWORKSPACE->m_renderOffset->value() != Vector2D{} || PWORKSPACE->m_alpha->isBeingAnimated() ||
        PWORKSPACE->m_alpha->value() < 1.F)
        return false;

    if (!Desktop::fadingOutState()->fadeouts().empty())
        return false;

    static auto  PBLURSIZE   = CConfigValue<Config::INTEGER>("decoration:blur:size");
    static auto  PBLURPASSES = CConfigValue<Config::INTEGER>("decoration:blur:passes");
    const int    passes      = std::clamp(sc<int>(*PBLURPASSES), 1, 8);
    const double blurRadius  = sc<double>(std::max<int64_t>(1, *PBLURSIZE)) * sc<double>(1 << passes);
    const double margin      = std::ceil(blurRadius / std::max(0.5, sc<double>(pMonitor->m_scale))) + 24.0;

    const bool   selfTransformed = pWindow->effects().hasActiveTransformers();
    CBox         queryBox        = pWindow->getWindowMainSurfaceBox();
    queryBox.translate(pWindow->presentation().floatingOffset());
    queryBox.expand(margin);

    bool seenSelf = false;
    for (const auto& w : Desktop::windowState()->windows()) {
        if (!w)
            continue;

        if (w == pWindow) {
            seenSelf = true;
            continue;
        }

        if (!w->mapped() || w->isHidden() || !w->presentation().renderPresentation().alphaVisible || !(w)->presentation().visibleOn(pMonitor))
            continue;

        if (w->presentation().onSpecialWorkspace() || (w->m_state & WINDOW_STATE_PINNED))
            continue;

        // Floating windows are rendered in window-list order after all tiled windows.
        if (w->isFloating() && seenSelf)
            continue;

        if (selfTransformed || w->effects().hasActiveTransformers() || w->m_ruleApplicator->dimAround().valueOrDefault())
            return false;

        CBox otherBox = w->getFullWindowBoundingBox();
        otherBox.translate(w->presentation().floatingOffset());
        if (!otherBox.intersection(queryBox).empty())
            return false;
    }

    return true;
}

bool IHyprRenderer::shouldUseNewBlurOptimizations(CRenderContext& ctx, PHLLS pLayer, PHLWINDOW pWindow) {
    if (ctx.m_renderingSnapshot)
        return false;

    static auto PBLURNEWOPTIMIZE = CConfigValue<Config::BOOL>("decoration:blur:new_optimizations");
    static auto PBLURXRAY        = CConfigValue<Config::BOOL>("decoration:blur:xray");

    if (ctx.readOnlyEffects() ? !ctx.sceneResources()->canPrecomputeBlur() : (!getBlurTexture(ctx) && !preBlurQueued(ctx)))
        return false;

    if (blurProviderRequiresLiveBlur())
        return false;

    if (pWindow && pWindow->m_ruleApplicator->xray().hasValue() && !pWindow->m_ruleApplicator->xray().valueOrDefault())
        return false;

    if (pLayer && pLayer->m_ruleApplicator->xray().valueOrDefault() == 0)
        return false;

    if (*PBLURXRAY)
        return true;

    if (*PBLURNEWOPTIMIZE && pWindow && !pWindow->presentation().onSpecialWorkspace()) {
        if (!pWindow->isFloating())
            return true;

        const auto PMONITOR  = ctx.m_data.pMonitor.lock();
        const bool BLURREADY = ctx.readOnlyEffects() ? (ctx.sceneResources() && (!ctx.sceneResources()->blurDirty() || preBlurQueued(ctx))) :
                                                       (PMONITOR && (!PMONITOR->m_blurFBDirty || preBlurQueued(ctx)));
        if (BLURREADY && floatingWindowHasBackdropOnly(PMONITOR, pWindow))
            return true;
    }

    if ((pLayer && pLayer->m_ruleApplicator->xray().valueOrDefault() == 1) || (pWindow && pWindow->m_ruleApplicator->xray().valueOrDefault()))
        return true;

    return false;
}

void IHyprRenderer::initMissingAssetTexture() {

    const auto CAIROSURFACE = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 512, 512);
    const auto CAIRO        = cairo_create(CAIROSURFACE);

    cairo_set_antialias(CAIRO, CAIRO_ANTIALIAS_NONE);
    cairo_save(CAIRO);
    cairo_set_source_rgba(CAIRO, 0, 0, 0, 1);
    cairo_set_operator(CAIRO, CAIRO_OPERATOR_SOURCE);
    cairo_paint(CAIRO);
    cairo_set_source_rgba(CAIRO, 1, 0, 1, 1);
    cairo_rectangle(CAIRO, 256, 0, 256, 256);
    cairo_fill(CAIRO);
    cairo_rectangle(CAIRO, 0, 256, 256, 256);
    cairo_fill(CAIRO);
    cairo_restore(CAIRO);

    cairo_surface_flush(CAIROSURFACE);

    auto tex = createTexture(CAIROSURFACE);

    cairo_surface_destroy(CAIROSURFACE);
    cairo_destroy(CAIRO);

    m_missingAssetTexture = tex;
}

void IHyprRenderer::initAssets() {
    initMissingAssetTexture();

    m_screencopyDeniedTexture = renderText("Permission denied to share screen", Colors::WHITE, 20);
}

SP<ITexture> IHyprRenderer::renderText(const std::string& text, CHyprColor col, int pt, bool italic, const std::string& fontFamily, int maxWidth, int weight) {
    static auto           FONT = CConfigValue<std::string>("misc:font_family");

    const auto            FONTFAMILY = fontFamily.empty() ? *FONT : fontFamily;
    const auto            FONTSIZE   = pt;
    const auto            COLOR      = col;

    PangoFontMap*         fontMap    = pango_cairo_font_map_get_default();
    PangoContext*         context    = pango_font_map_create_context(fontMap);
    PangoLayout*          layoutText = pango_layout_new(context);
    PangoFontDescription* pangoFD    = pango_font_description_new();
    g_object_unref(context);

    pango_font_description_set_family_static(pangoFD, FONTFAMILY.c_str());
    pango_font_description_set_absolute_size(pangoFD, FONTSIZE * PANGO_SCALE);
    pango_font_description_set_style(pangoFD, italic ? PANGO_STYLE_ITALIC : PANGO_STYLE_NORMAL);
    pango_font_description_set_weight(pangoFD, sc<PangoWeight>(weight));
    pango_layout_set_font_description(layoutText, pangoFD);
    pango_layout_set_text(layoutText, text.c_str(), -1);

    if (maxWidth > 0) {
        pango_layout_set_width(layoutText, maxWidth * PANGO_SCALE);
        pango_layout_set_ellipsize(layoutText, PANGO_ELLIPSIZE_END);
    }

    PangoRectangle rectInk = {}, rectLog = {};
    pango_layout_get_pixel_extents(layoutText, &rectInk, &rectLog);
    int  textW = std::max(rectLog.width, rectInk.x + rectInk.width);
    int  textH = std::max(rectLog.height, rectInk.y + rectInk.height);

    auto CAIROSURFACE = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, textW, textH);
    auto CAIRO        = cairo_create(CAIROSURFACE);

    cairo_set_source_rgba(CAIRO, COLOR.r, COLOR.g, COLOR.b, COLOR.a);
    cairo_move_to(CAIRO, 0, 0);
    pango_cairo_show_layout(CAIRO, layoutText);

    pango_font_description_free(pangoFD);
    g_object_unref(layoutText);

    cairo_surface_flush(CAIROSURFACE);
    auto tex = createTexture(CAIROSURFACE);

    cairo_destroy(CAIRO);
    cairo_surface_destroy(CAIROSURFACE);

    return tex;
}

SP<ITexture> IHyprRenderer::renderText(Hyprgraphics::CTextResource::STextResourceData&& data) {
    auto res = makeAtomicShared<Hyprgraphics::CTextResource>(std::move(data));
    Render::asyncResourceGatherer()->enqueue(res);
    Render::asyncResourceGatherer()->await(res);

    if (!res->m_asset.cairoSurface)
        return nullptr;

    return createTexture(res->m_asset.pixelSize.x, res->m_asset.pixelSize.y, res->m_asset.cairoSurface->data());
}

void IHyprRenderer::ensureLockTexturesRendered(bool load) {
    static bool loaded = false;

    if (loaded == load)
        return;

    loaded = load;

    if (load) {
        // this will cause a small hitch. I don't think we can do much, other than wasting VRAM and having this loaded all the time.
        m_lockDeadTexture  = loadAsset("lockdead.png");
        m_lockDead2Texture = loadAsset("lockdead2.png");
        m_lockDead3Texture = loadAsset("lockdead.png");

        const auto VT = Core::compositor()->getVTNr();

        m_lockTtyTextTexture = renderText(std::format("Running on tty {}", VT.has_value() ? std::to_string(*VT) : "unknown"), CHyprColor{0.9F, 0.9F, 0.9F, 0.7F}, 20, true);
    } else {
        m_lockDeadTexture.reset();
        m_lockDead2Texture.reset();
        m_lockDead3Texture.reset();
        m_lockTtyTextTexture.reset();
    }
}

void IHyprRenderer::renderLockscreen(CRenderContext& ctx, PHLMONITOR pMonitor, const Time::steady_tp& now, const CBox& geometry) {
    TRACY_GPU_ZONE("RenderLockscreen");

    const bool LOCKED = SessionLock::mgr()->isSessionLocked();
    if (!LOCKED) {
        ensureLockTexturesRendered(false);
        return;
    }

    static auto PSESSIONLOCKXRAY = CConfigValue<Config::BOOL>("misc:session_lock_xray");

    renderSessionLockPrimer(ctx, pMonitor);
    if (!*PSESSIONLOCKXRAY)
        SessionLock::mgr()->onLockShieldRenderedOnMonitor(pMonitor->m_id);

    const auto PSLS              = SessionLock::mgr()->getSessionLockSurfaceForMonitor(pMonitor->m_id);
    const bool RENDERLOCKMISSING = PSLS.expired() && SessionLock::mgr()->shallConsiderLockMissing();

    ensureLockTexturesRendered(RENDERLOCKMISSING);

    if (RENDERLOCKMISSING)
        renderSessionLockMissing(ctx, pMonitor);
    else if (PSLS) {
        renderSessionLockSurface(ctx, PSLS, pMonitor, now);
        SessionLock::mgr()->onLockscreenRenderedOnMonitor(pMonitor->m_id);

        // render layers and then their popups for abovelock rule
        for (auto const& lsl : pMonitor->m_layerSurfaceLayers) {
            for (auto const& ls : lsl) {
                renderLayer(ctx, ls.lock(), pMonitor, now, false, true);
            }
        }
        for (auto const& lsl : pMonitor->m_layerSurfaceLayers) {
            for (auto const& ls : lsl) {
                renderLayer(ctx, ls.lock(), pMonitor, now, true, true);
            }
        }
    }
}

void IHyprRenderer::renderSessionLockPrimer(CRenderContext& ctx, PHLMONITOR pMonitor) {
    static auto PSESSIONLOCKXRAY = CConfigValue<Config::BOOL>("misc:session_lock_xray");
    if (*PSESSIONLOCKXRAY)
        return;

    CRectPassElement::SRectData data;
    data.color = CHyprColor(0, 0, 0, 1.f);
    data.box   = CBox{{}, pMonitor->m_transformedSize};

    addPassElement(ctx, makeUnique<CRectPassElement>(data));
}

void IHyprRenderer::renderSessionLockMissing(CRenderContext& ctx, PHLMONITOR pMonitor) {
    if (Core::compositor()->m_startLocked && !Core::compositor()->m_startLockedCommand.empty())
        return;

    const bool ANY_PRESENT = SessionLock::mgr()->anySessionLockSurfacesPresent();

    // ANY_PRESENT: render image2, without instructions. Lock still "alive", unless texture dead
    // else: render image, with instructions. Lock is gone.
    CBox                         monbox = {{}, pMonitor->m_transformedSize};
    CTexPassElement::SRenderData data;
    if (Core::compositor()->m_startLocked && Core::compositor()->m_startLockedCommand.empty())
        data.tex = m_lockDead3Texture;
    else
        data.tex = (ANY_PRESENT) ? m_lockDead2Texture : m_lockDeadTexture;
    data.box = monbox;
    data.a   = 1;

    addPassElement(ctx, makeUnique<CTexPassElement>(data));

    if (!ANY_PRESENT && m_lockTtyTextTexture) {
        // also render text for the tty number
        CBox texbox = {{}, m_lockTtyTextTexture->m_size};
        data.tex    = m_lockTtyTextTexture;
        data.box    = texbox;

        addPassElement(ctx, makeUnique<CTexPassElement>(std::move(data)));
    }
}

SP<ITexture> IHyprRenderer::renderSplash(const std::function<SP<ITexture>(const int, const int, unsigned char* const)>& handleData, const int fontSize, const int maxWidth,
                                         const int maxHeight) {
    static auto PSPLASHCOLOR = CConfigValue<Config::INTEGER>("misc:col.splash");
    static auto PSPLASHFONT  = CConfigValue<std::string>("misc:splash_font_family");
    static auto FALLBACKFONT = CConfigValue<std::string>("misc:font_family");

    const auto  FONTFAMILY = *PSPLASHFONT != STRVAL_EMPTY ? *PSPLASHFONT : *FALLBACKFONT;
    const auto  COLOR      = CHyprColor(*PSPLASHCOLOR);

    const auto  CAIROSURFACE = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, maxWidth, maxHeight);
    const auto  CAIRO        = cairo_create(CAIROSURFACE);

    cairo_set_antialias(CAIRO, CAIRO_ANTIALIAS_GOOD);
    cairo_save(CAIRO);
    cairo_set_source_rgba(CAIRO, 0, 0, 0, 0);
    cairo_set_operator(CAIRO, CAIRO_OPERATOR_SOURCE);
    cairo_paint(CAIRO);
    cairo_restore(CAIRO);

    PangoLayout*          layoutText = pango_cairo_create_layout(CAIRO);
    PangoFontDescription* pangoFD    = pango_font_description_new();

    pango_font_description_set_family_static(pangoFD, FONTFAMILY.c_str());
    pango_font_description_set_absolute_size(pangoFD, fontSize * PANGO_SCALE);
    pango_font_description_set_style(pangoFD, PANGO_STYLE_NORMAL);
    pango_font_description_set_weight(pangoFD, PANGO_WEIGHT_NORMAL);
    pango_layout_set_font_description(layoutText, pangoFD);

    cairo_set_source_rgba(CAIRO, COLOR.r, COLOR.g, COLOR.b, COLOR.a);
    int textW = 0, textH = 0;
    pango_layout_set_text(layoutText, Core::compositor()->m_currentSplash.c_str(), -1);
    pango_layout_get_size(layoutText, &textW, &textH);
    textW = std::ceil((float)textW / PANGO_SCALE + fontSize / 10.f);
    textH = std::ceil((float)textH / PANGO_SCALE + fontSize / 10.f);

    cairo_move_to(CAIRO, 0, 0);
    pango_cairo_show_layout(CAIRO, layoutText);

    pango_font_description_free(pangoFD);
    g_object_unref(layoutText);

    cairo_surface_flush(CAIROSURFACE);

    const auto smallSurf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, textW, textH);
    const auto small     = cairo_create(smallSurf);
    cairo_set_source_surface(small, CAIROSURFACE, 0, 0);
    cairo_rectangle(small, 0, 0, textW, textH);
    cairo_set_operator(small, CAIRO_OPERATOR_SOURCE);
    cairo_fill(small);
    cairo_surface_flush(smallSurf);

    auto tex = handleData(textW, textH, cairo_image_surface_get_data(smallSurf));

    cairo_surface_destroy(smallSurf);
    cairo_destroy(small);

    cairo_surface_destroy(CAIROSURFACE);
    cairo_destroy(CAIRO);
    return tex;
}
