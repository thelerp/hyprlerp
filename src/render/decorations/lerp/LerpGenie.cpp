#include "LerpGenie.hpp"

#include "../../../animation/AnimationManager.hpp"
#include "../../../debug/log/Logger.hpp"
#include "../../../desktop/rule/windowRule/WindowRuleApplicator.hpp"
#include "../../../desktop/view/window/Window.hpp"
#include "../../../helpers/math/Math.hpp"
#include "../../../output/Monitor.hpp"
#include "../../OpenGL.hpp"
#include "../../Renderer.hpp"
#include "../../pass/ClearPassElement.hpp"

#include <hyprutils/animation/BezierCurve.hpp>

#include <algorithm>
#include <cmath>
#include <unordered_map>

using namespace LerpDecor;

namespace {
    constexpr uint32_t GENIE_BLUR_IDLE_RELEASE_FRAMES = 300;

    // Pooled per monitor to avoid reallocating or thrashing FP16 framebuffers across monitors.
    struct SGenieBlurPoolEntry {
        SP<Render::IFramebuffer> fb;
        uint32_t                 idleFrames = 0;
    };
    std::unordered_map<PHLMONITORREF, SGenieBlurPoolEntry> g_blurFBs;

    double smoothstep(double from, double to, double value) {
        const double t = std::clamp((value - from) / (to - from), 0.0, 1.0);
        return t * t * (3 - 2 * t);
    }

    Vector2D deformPoint(const CBox& source, const CBox& frame, const CBox& target, double progress, double u, double v) {
        const double NECK   = smoothstep(0, 0.4, progress);
        const double FALL   = smoothstep(0.35, 1, progress);
        const double END    = target.y + target.h / 2;
        const double TOP    = std::lerp(frame.y, END, FALL);
        const double BOTTOM = std::lerp(frame.y + frame.h, END, NECK);
        const double X      = source.x + source.w * u, Y = source.y + source.h * v;
        const double V      = (Y - frame.y) / frame.h;
        const double PULL   = FALL + (1 - FALL) * NECK * smoothstep(0, 1, V);
        const double LEFT   = std::lerp(frame.x, target.x, PULL);
        const double RIGHT  = std::lerp(frame.x + frame.w, target.x + target.w, PULL);
        // Deform relative to the window frame so shadow padding does not delay the neck.
        return {std::lerp(LEFT, RIGHT, (X - frame.x) / frame.w), std::lerp(TOP, BOTTOM, V)};
    }

    CBox poseBounds(const CBox& source, const CBox& frame, const CBox& target, double progress) {
        const Vector2D P00   = deformPoint(source, frame, target, progress, 0, 0);
        const Vector2D P10   = deformPoint(source, frame, target, progress, 1, 0);
        const Vector2D P01   = deformPoint(source, frame, target, progress, 0, 1);
        const Vector2D P11   = deformPoint(source, frame, target, progress, 1, 1);
        const double   MIN_X = std::min({P00.x, P10.x, P01.x, P11.x});
        const double   MAX_X = std::max({P00.x, P10.x, P01.x, P11.x});
        const double   MIN_Y = std::min({P00.y, P10.y, P01.y, P11.y});
        const double   MAX_Y = std::max({P00.y, P10.y, P01.y, P11.y});
        return {MIN_X, MIN_Y, MAX_X - MIN_X, MAX_Y - MIN_Y};
    }

    CBox unionBox(const CBox& a, const CBox& b) {
        if (a.empty())
            return b;
        if (b.empty())
            return a;
        const double MIN_X = std::min(a.x, b.x), MIN_Y = std::min(a.y, b.y);
        const double MAX_X = std::max(a.x + a.w, b.x + b.w), MAX_Y = std::max(a.y + a.h, b.y + b.h);
        return {MIN_X, MIN_Y, MAX_X - MIN_X, MAX_Y - MIN_Y};
    }

    double maxCornerTravelPx(const CBox& source, const CBox& frame, const CBox& target, double a, double b, double scale) {
        double best = 0;
        for (double u : {0.0, 1.0}) {
            for (double v : {0.0, 1.0}) {
                const Vector2D D = (deformPoint(source, frame, target, a, u, v) - deformPoint(source, frame, target, b, u, v)) * scale;
                best             = std::max(best, std::hypot(D.x, D.y));
            }
        }
        return best;
    }

    SP<Render::IFramebuffer> acquireBlurFB(const PHLMONITOR& monitor, const SP<Render::IFramebuffer>& snapshot) {
        if (!monitor || Style::minimizeExposure() <= 0 || !g_pHyprRenderer->fp16Supported())
            return nullptr;
        std::erase_if(g_blurFBs, [](const auto& kv) { return kv.first.expired(); });
        // Half-resolution accumulation gives 4x more motion-blur samples at the same memory bandwidth.
        const Vector2D SIZE{std::max(1.0, std::floor(snapshot->m_size.x * 0.5)), std::max(1.0, std::floor(snapshot->m_size.y * 0.5))};
        auto&          entry = g_blurFBs[monitor];
        entry.idleFrames     = 0;
        auto& fb             = entry.fb;
        if (!fb)
            fb = g_pHyprRenderer->createFB("Genie motion exposure");
        if (!fb->isAllocated() || fb->m_size != SIZE || fb->m_drmFormat != DRM_FORMAT_ABGR16161616F) {
            if (!fb->alloc(sc<int>(SIZE.x), sc<int>(SIZE.y), DRM_FORMAT_ABGR16161616F)) {
                g_blurFBs.erase(monitor);
                return nullptr;
            }
        }
        fb->setImageDescription(snapshot->imageDescription());
        return fb;
    }

    void appendMesh(std::vector<SMeshRenderVertex>& out, const CBox& source, const CBox& frame, const CBox& target, const Vector2D& output, double progress) {
        constexpr int STRIPS = 32;
        const double  NECK   = smoothstep(0, 0.4, progress);
        const double  FALL   = smoothstep(0.35, 1, progress);
        const double  END    = target.y + target.h / 2;
        const double  TOP    = std::lerp(frame.y, END, FALL);
        const double  BOTTOM = std::lerp(frame.y + frame.h, END, NECK);
        const auto    VERTEX = [&](double u, double v) -> SMeshRenderVertex {
            const double X     = source.x + source.w * u, Y = source.y + source.h * v;
            const double V     = (Y - frame.y) / frame.h;
            const double PULL  = FALL + (1 - FALL) * NECK * smoothstep(0, 1, V);
            const double LEFT  = std::lerp(frame.x, target.x, PULL);
            const double RIGHT = std::lerp(frame.x + frame.w, target.x + target.w, PULL);
            return {sc<float>(std::lerp(LEFT, RIGHT, (X - frame.x) / frame.w) / output.x), sc<float>(std::lerp(TOP, BOTTOM, V) / output.y), sc<float>(X / output.x),
                    sc<float>(Y / output.y)};
        };
        for (int i = 0; i < STRIPS; ++i) {
            const double A = sc<double>(i) / STRIPS, B = sc<double>(i + 1) / STRIPS;
            for (const auto& point : {VERTEX(0, A), VERTEX(0, B), VERTEX(1, A), VERTEX(1, A), VERTEX(0, B), VERTEX(1, B)})
                out.push_back(point);
        }
    }

    class CGeniePass : public IPassElement {
      public:
        CGeniePass(SP<Render::IFramebuffer> snapshot, SP<Render::IFramebuffer> blur, const CBox& source, const CBox& frame, const CBox& target, const Vector2D& output,
                   const std::vector<float>& poses, bool privateContent) :
            m_snapshot(snapshot), m_blur(blur), m_poseCount(poses.size()), m_private(privateContent) {
            constexpr size_t VERTS_PER_POSE = 32 * 6;
            m_vertices.reserve(poses.size() * VERTS_PER_POSE);
            for (float pose : poses) {
                appendMesh(m_vertices, source, frame, target, output, pose);
                m_bounds = unionBox(m_bounds, poseBounds(source, frame, target, pose));
            }
            m_bounds = m_bounds.intersection({0, 0, output.x, output.y});
        }

        std::vector<UP<IPassElement>> draw(Render::CRenderContext& ctx) override {
            const auto GL      = g_pHyprRenderer->glBackend();
            const auto MONITOR = ctx.m_data.pMonitor.lock();
            if (!GL || !MONITOR || m_bounds.empty() || m_vertices.empty() || !ctx.shouldRenderContent(m_private))
                return {};
            const CBox BOX{0, 0, MONITOR->m_transformedSize.x, MONITOR->m_transformedSize.y};
            const CBox PHYS_BOUNDS     = m_bounds.copy().scale(MONITOR->m_scale).expand(4).round().intersection(BOX);
            CRegion    compositeDamage = ctx.m_data.damage.copy();
            compositeDamage.intersect(PHYS_BOUNDS);
            if (compositeDamage.empty())
                return {};

            if (m_blur && m_poseCount > 1) {
                CBox blurBox = compositeDamage.getExtents();
                if (ctx.m_data.transformDamage) {
                    const auto TR = Math::wlTransformToHyprutils(Math::invertTransform(MONITOR->m_transform));
                    blurBox.transform(TR, MONITOR->m_transformedSize.x, MONITOR->m_transformedSize.y);
                }
                const Vector2D SCALE{m_blur->m_size.x / std::max(1.0, m_snapshot->m_size.x), m_blur->m_size.y / std::max(1.0, m_snapshot->m_size.y)};
                blurBox = CBox{blurBox.x * SCALE.x, blurBox.y * SCALE.y, blurBox.w * SCALE.x, blurBox.h * SCALE.y}.expand(2).round().intersection(
                    {0, 0, m_blur->m_size.x, m_blur->m_size.y});
                if (blurBox.empty())
                    return {};
                CRegion blurDamage{blurBox};
                {
                    auto state       = ctx.saveDrawState();
                    auto framebuffer = g_pHyprRenderer->bindTempFB(ctx, m_blur);
                    ctx.m_data.renderModif     = {};
                    ctx.m_data.clipBox         = {};
                    ctx.m_data.transformDamage = false;
                    ctx.m_data.damage          = blurDamage;
                    g_pHyprRenderer->draw(ctx, CClearPassElement::SClearData{CHyprColor{0, 0, 0, 0}}, blurDamage);
                    const bool BLEND = GL->blendEnabled();
                    const Render::CScopeGuard restoreBlend([GL, BLEND] {
                        GL->blendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                        GL->blend(BLEND);
                    });
                    GL->blend(true);
                    GL->blendFunc(GL_ONE, GL_ONE);
                    GL->renderTextureMesh(ctx, m_snapshot->getTexture(), BOX, m_vertices, {.damage = &blurDamage, .a = 1.F / sc<float>(m_poseCount), .allowDim = false});
                }
                GL->renderTexture(ctx, m_blur->getTexture(), BOX, {.damage = &compositeDamage, .allowDim = false});
            } else {
                GL->renderTextureMesh(ctx, m_snapshot->getTexture(), BOX, m_vertices, {.damage = &compositeDamage, .allowDim = false});
            }
            return {};
        }

        bool                needsLiveBlur(Render::CRenderContext&) override { return false; }
        bool                needsPrecomputeBlur(Render::CRenderContext&) override { return false; }
        const char*         passName() override { return "CLerpGeniePass"; }
        ePassElementType    type() override { return EK_CUSTOM; }
        std::optional<CBox> boundingBox(Render::CRenderContext&) override { return m_bounds; }

      private:
        SP<Render::IFramebuffer>       m_snapshot, m_blur;
        CBox                           m_bounds;
        std::vector<SMeshRenderVertex> m_vertices;
        size_t                         m_poseCount;
        bool                           m_private;
    };
}

UP<CGenie> CGenie::capture(PHLWINDOW window, const CBox& target, float from, SP<Render::IFramebuffer> provided) {
    const auto  MONITOR = window ? window->m_monitor.lock() : nullptr;
    const char* WHY     = !MONITOR ? "window has no monitor" :
        !Style::motionEnabled()    ? "window motion is off" :
        !g_pHyprRenderer->glBackend() ? "no GL backend" :
        window->m_ruleApplicator->noAnim().valueOrDefault() ? "noanim rule" :
                                                              nullptr;
    if (WHY) {
        LOG(Log::DEBUG, "[lerp-decor] genie capture refused: {}", WHY);
        return nullptr;
    }
    const auto BOX = target.intersection({0, 0, MONITOR->m_size.x, MONITOR->m_size.y});
    if (BOX.empty()) {
        LOG(Log::DEBUG, "[lerp-decor] genie capture refused: target box {}x{}+{}+{} is outside the monitor", target.w, target.h, target.x, target.y);
        return nullptr;
    }
    const auto SNAPSHOT = provided ? provided : g_pHyprRenderer->makeSnapshotFB(window);
    if (!SNAPSHOT || !SNAPSHOT->isAllocated()) {
        LOG(Log::DEBUG, "[lerp-decor] genie capture refused: snapshot not allocated");
        return nullptr;
    }
    auto effect = UP<CGenie>(new CGenie(window, BOX, SNAPSHOT, from));
    if (effect->m_source.empty() || effect->m_frame.empty()) {
        LOG(Log::DEBUG, "[lerp-decor] genie capture refused: empty {} (source {}x{}, frame {}x{})", effect->m_source.empty() ? "source" : "frame", effect->m_source.w,
            effect->m_source.h, effect->m_frame.w, effect->m_frame.h);
        return nullptr;
    }
    effect->m_blur = acquireBlurFB(MONITOR, SNAPSHOT);
    return effect;
}

CGenie::CGenie(PHLWINDOW window, const CBox& target, SP<Render::IFramebuffer> snapshot, float from) :
    m_window(window), m_monitor(window->m_monitor), m_workspace(window->m_workspace), m_target(target),
    m_windowBox(window->geometricBox(Desktop::View::IGeometric::GEOMETRIC_CURRENT)), m_snapshot(snapshot),
    m_private(window->m_ruleApplicator->noScreenShare().valueOrDefault()) {
    const auto MONITOR = monitor();
    m_source           = window->getFullWindowBoundingBox().translate(-MONITOR->m_position).intersection({0, 0, MONITOR->m_size.x, MONITOR->m_size.y});
    m_frame            = window->getWindowBoxUnified(Desktop::View::RESERVED_EXTENTS).translate(-MONITOR->m_position);
    Animation::mgr()->createAnimation(from, m_progress, Style::minimize(), AVARDAMAGE_NONE);
    m_progress->setUpdateCallback([this](auto) { damage(); });
}

CGenie::~CGenie() {
    if (m_progress)
        m_progress->resetAllCallbacks();
    damage();
}

void CGenie::toward(bool minimized) {
    const float GOAL = minimized ? 1.F : 0.F;
    m_from           = m_progress->value();
    if (std::abs(m_from - GOAL) < 0.001F) {
        m_progress->setValueAndWarp(GOAL);
        damage();
        return;
    }
    m_config          = makeShared<Style::Config>(*Style::minimize());
    m_config->pValues = m_config;
    m_config->internalSpeed *= std::abs(GOAL - m_from);
    m_config->internalSpeed = std::max(0.1F, m_config->internalSpeed);
    m_progress->setConfig(m_config);
    *m_progress = GOAL;
    damage();
}

void CGenie::paint(Render::CRenderContext& ctx) const {
    const auto MONITOR = monitor();
    if (!MONITOR)
        return;
    const auto         W       = m_window.lock();
    const float        CURRENT = m_progress->value();
    std::vector<float> poses{CURRENT};
    if (m_blur && m_config && Style::minimizeExposure() > 0) {
        const auto  CURVE    = Animation::mgr()->getBezier(m_progress->getBezierName());
        const float PHASE    = m_progress->getPercent();
        const float SHUTTER  = sc<float>(Style::minimizeExposure()) / (m_config->internalSpeed * 100.F);
        const float LO       = std::min(m_from, CURRENT), HI = std::max(m_from, CURRENT);
        const auto  sampleAt = [&](float t) {
            const float CLAMPED = std::clamp(t, 0.F, 1.F);
            const float VALUE   = std::lerp(m_from, m_progress->goal(), CURVE ? CURVE->getYForPoint(CLAMPED) : CLAMPED);
            return std::clamp(VALUE, LO, HI);
        };
        const float  EARLIEST = sampleAt(PHASE - SHUTTER);
        const double TRAIL_PX = maxCornerTravelPx(m_source, m_frame, m_target, CURRENT, EARLIEST, MONITOR->m_scale);
        if (TRAIL_PX >= 1.5) {
            const CBox       BOUNDS         = unionBox(poseBounds(m_source, m_frame, m_target, CURRENT), poseBounds(m_source, m_frame, m_target, EARLIEST))
                                                  .intersection({0, 0, MONITOR->m_size.x, MONITOR->m_size.y});
            const double     HALF_AREA_PX   = BOUNDS.w * BOUNDS.h * MONITOR->m_scale * MONITOR->m_scale * 0.25;
            constexpr double PIXEL_BUDGET   = 8'000'000.0;
            const int        VEL_SAMPLES    = std::clamp(sc<int>(std::ceil(TRAIL_PX / 8.0)) + 1, 2, 12);
            const int        BUDGET_SAMPLES = std::clamp(sc<int>(PIXEL_BUDGET / std::max(HALF_AREA_PX, 1.0)), 6, 12);
            const int        SAMPLES        = std::min(VEL_SAMPLES, BUDGET_SAMPLES);
            for (int i = 1; i < SAMPLES; ++i) {
                const float POSE = sampleAt(PHASE - SHUTTER * sc<float>(i) / sc<float>(SAMPLES - 1));
                if (std::abs(POSE - poses.back()) > 1e-4F)
                    poses.push_back(POSE);
            }
        }
    }
    Render::IHyprRenderer::addPassElement(ctx, makeUnique<CGeniePass>(m_snapshot, m_blur, m_source, m_frame, m_target, MONITOR->m_size, poses,
                                                                      m_private || (W && W->m_ruleApplicator->noScreenShare().valueOrDefault())));
}

CBox CGenie::currentBounds() const {
    const auto MONITOR = monitor();
    if (!MONITOR || !m_progress)
        return {};
    const float CURRENT = m_progress->value();
    CBox        bounds  = poseBounds(m_source, m_frame, m_target, CURRENT);
    if (m_blur && m_config && Style::minimizeExposure() > 0) {
        const auto  CURVE    = Animation::mgr()->getBezier(m_progress->getBezierName());
        const float PHASE    = m_progress->getPercent();
        const float SHUTTER  = sc<float>(Style::minimizeExposure()) / (m_config->internalSpeed * 100.F);
        const float T        = std::clamp(PHASE - SHUTTER, 0.F, 1.F);
        const float VALUE    = std::lerp(m_from, m_progress->goal(), CURVE ? CURVE->getYForPoint(T) : T);
        const float EARLIEST = std::clamp(VALUE, std::min(m_from, CURRENT), std::max(m_from, CURRENT));
        bounds               = unionBox(bounds, poseBounds(m_source, m_frame, m_target, EARLIEST));
    }
    return bounds.intersection({0, 0, MONITOR->m_size.x, MONITOR->m_size.y});
}

bool CGenie::finished() const {
    return !m_progress || !m_progress->isBeingAnimated() || std::abs(m_progress->value() - m_progress->goal()) < 0.001F;
}

void CGenie::close() {
    if (const auto W = m_window.lock())
        m_private |= W->m_ruleApplicator->noScreenShare().valueOrDefault();
    m_closing = true;
    m_window.reset();
    toward(true);
}

bool CGenie::valid() const {
    const auto W         = m_window.lock();
    const auto WORKSPACE = m_workspace.lock();
    return (m_closing || validMapped(W)) && monitor() && WORKSPACE && WORKSPACE->visible();
}

bool CGenie::sameDestination(PHLWINDOW window) const {
    return window->m_monitor == m_monitor && window->m_workspace == m_workspace && window->geometricBox(Desktop::View::IGeometric::GEOMETRIC_GOAL) == m_windowBox;
}

PHLMONITOR CGenie::monitor() const {
    return m_monitor.lock();
}

void CGenie::damage() {
    const auto M = monitor();
    if (!M)
        return;
    const CBox MON_PHYS{0, 0, M->m_transformedSize.x, M->m_transformedSize.y};
    const CBox CUR = currentBounds().scale(M->m_scale).expand(6).round().intersection(MON_PHYS);
    if (!m_lastDamaged.empty())
        M->addDamage(m_lastDamaged);
    if (!CUR.empty())
        M->addDamage(CUR);
    m_lastDamaged = CUR;
}

void CGenie::tickIdle(PHLMONITOR monitor, bool active) {
    std::erase_if(g_blurFBs, [](const auto& kv) { return kv.first.expired(); });
    if (!monitor)
        return;
    const auto it = g_blurFBs.find(monitor);
    if (it == g_blurFBs.end())
        return;
    if (active) {
        it->second.idleFrames = 0;
        return;
    }
    if (!Style::motionEnabled() || Style::minimizeExposure() <= 0 || ++it->second.idleFrames >= GENIE_BLUR_IDLE_RELEASE_FRAMES) {
        if (it->second.fb)
            it->second.fb->release();
        g_blurFBs.erase(it);
    }
}

void CGenie::releaseIdle() {
    for (auto& [_, entry] : g_blurFBs)
        if (entry.fb)
            entry.fb->release();
    g_blurFBs.clear();
}

void CGenie::releaseMonitor(PHLMONITOR monitor) {
    if (monitor) {
        if (const auto it = g_blurFBs.find(monitor); it != g_blurFBs.end()) {
            if (it->second.fb)
                it->second.fb->release();
            g_blurFBs.erase(it);
        }
    }
    std::erase_if(g_blurFBs, [](const auto& kv) { return kv.first.expired(); });
}

void CGenie::clearPass() {
    releaseIdle();
    if (!g_pHyprRenderer)
        return;
    auto& ctx = g_pHyprRenderer->context();
    ctx.m_pass.removeAllOfType("CLerpGeniePass");
    if (ctx.m_currentPass && ctx.m_currentPass != &ctx.m_pass)
        ctx.m_currentPass->removeAllOfType("CLerpGeniePass");
}
