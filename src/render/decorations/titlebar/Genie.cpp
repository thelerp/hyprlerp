#include "Genie.hpp"

#include "../../../animation/AnimationManager.hpp"
#include "../../../debug/log/Logger.hpp"
#include "../../../desktop/rule/windowRule/WindowRuleApplicator.hpp"
#include "../../../desktop/view/window/Window.hpp"
#include "../../../desktop/view/window/WindowPresentation.hpp"
#include "../../../helpers/math/Math.hpp"
#include "../../../output/Monitor.hpp"
#include "../../OpenGL.hpp"
#include "../../Renderer.hpp"

#include <hyprutils/animation/BezierCurve.hpp>

#include <algorithm>
#include <array>
#include <cmath>

using namespace TitleBarDecor;

namespace {
    struct SGeniePose {
        double dockY        = 0.0;
        double bend         = 0.0;
        double stretch      = 0.0;
        double slide        = 0.0;
        double topFrameY    = 0.0;
        double frameY       = 0.0;
        double yScale       = 1.0;
        double visY0        = 0.0;
        double visY1        = 0.0;
        double funnelOrigin = 0.0;
        double funnelSpan   = 1.0;
        bool   downward     = true;

        double screenY(double sourceY) const {
            return topFrameY + (sourceY - frameY) * yScale;
        }

        bool visible() const {
            return yScale > 1e-4 && (visY1 - visY0) * yScale > 0.5;
        }
    };

    struct SRowEdges {
        double left    = 0.0;
        double right   = 0.0;
        double screenY = 0.0;
    };

    double cosEase(double t) {
        const double C = std::clamp(t, 0.0, 1.0);
        return 0.5 - 0.5 * std::cos(M_PI * C);
    }

    // Two-stage macOS Genie curve driven by linear progress:
    // Stage 1 pins the leading edge while pinching the sides into a cosine S-curve funnel and
    // stretching the trailing edge into the dock slot. Stage 2 slides the leading edge through
    // that fixed screen-space funnel while proportionally foreshortening the window content.
    SGeniePose computePose(const CBox& source, const CBox& frame, const CBox& target, double progress) {
        const double P       = std::clamp(progress, 0.0, 1.0);
        const double BEND    = cosEase(P / 0.72);
        const double STRETCH = cosEase(P / 0.52);
        const double SLIDE_U = std::clamp((P - 0.31) / 0.69, 0.0, 1.0);
        const double SLIDE   = cosEase(SLIDE_U);
        const double DOCK_Y  = target.y + target.h * 0.5;
        const double FRAME_H = std::max(1.0, frame.h);

        SGeniePose   pose{
            .dockY    = DOCK_Y,
            .bend     = BEND,
            .stretch  = STRETCH,
            .slide    = SLIDE,
            .frameY   = frame.y,
            .downward = DOCK_Y >= frame.y + 1.0,
        };

        if (pose.downward) {
            const double TOP_Y = std::lerp(frame.y, DOCK_Y, SLIDE);
            const double BOT_Y = std::max(TOP_Y, std::lerp(frame.y + frame.h, DOCK_Y, STRETCH));
            pose.topFrameY     = TOP_Y;
            pose.yScale        = (BOT_Y - TOP_Y) / FRAME_H;
            const double CLIP  = std::max(DOCK_Y, std::lerp(source.y + source.h, DOCK_Y, std::clamp(STRETCH * 1.5, 0.0, 1.0)));
            pose.visY0         = source.y;
            pose.visY1         = pose.yScale > 1e-4 ? std::min(source.y + source.h, frame.y + (CLIP - TOP_Y) / pose.yScale) : source.y;
            pose.funnelOrigin  = frame.y;
            pose.funnelSpan    = std::max(1.0, DOCK_Y - frame.y);
        } else {
            const double BOT_Y = std::lerp(frame.y + frame.h, DOCK_Y, SLIDE);
            const double TOP_Y = std::min(BOT_Y, std::lerp(frame.y, DOCK_Y, STRETCH));
            pose.topFrameY     = TOP_Y;
            pose.yScale        = (BOT_Y - TOP_Y) / FRAME_H;
            const double CLIP  = std::min(DOCK_Y, std::lerp(source.y, DOCK_Y, std::clamp(STRETCH * 1.5, 0.0, 1.0)));
            pose.visY0         = pose.yScale > 1e-4 ? std::max(source.y, frame.y + (CLIP - TOP_Y) / pose.yScale) : source.y + source.h;
            pose.visY1         = source.y + source.h;
            pose.funnelOrigin  = frame.y + frame.h;
            pose.funnelSpan    = std::max(1.0, pose.funnelOrigin - DOCK_Y);
        }
        return pose;
    }

    SRowEdges rowEdges(const SGeniePose& pose, const CBox& frame, const CBox& target, double sourceY) {
        const double SCREEN_Y = pose.screenY(sourceY);
        const double RAW_S    = pose.downward ? (SCREEN_Y - pose.funnelOrigin) / pose.funnelSpan : (pose.funnelOrigin - SCREEN_Y) / pose.funnelSpan;
        const double S        = std::clamp(RAW_S, 0.0, 1.0);
        const double FUNNEL   = 0.5 - 0.5 * std::cos(M_PI * S);
        const double PULL     = pose.bend * FUNNEL;
        return {
            .left    = std::lerp(frame.x, target.x, PULL),
            .right   = std::lerp(frame.x + frame.w, target.x + target.w, PULL),
            .screenY = SCREEN_Y,
        };
    }

    std::array<Vector2D, 4> poseCorners(const SGeniePose& pose, const CBox& source, const CBox& frame, const CBox& target) {
        if (!pose.visible()) {
            const Vector2D left{target.x, pose.dockY};
            const Vector2D right{target.x + target.w, pose.dockY};
            return {left, right, left, right};
        }
        const double colT0 = (source.x - frame.x) / frame.w;
        const double colT1 = (source.x + source.w - frame.x) / frame.w;
        const auto   top   = rowEdges(pose, frame, target, pose.visY0);
        const auto   bot   = rowEdges(pose, frame, target, pose.visY1);
        return {
            Vector2D{std::lerp(top.left, top.right, colT0), top.screenY},
            Vector2D{std::lerp(top.left, top.right, colT1), top.screenY},
            Vector2D{std::lerp(bot.left, bot.right, colT0), bot.screenY},
            Vector2D{std::lerp(bot.left, bot.right, colT1), bot.screenY},
        };
    }

    CBox poseBounds(const SGeniePose& pose, const CBox& source, const CBox& frame, const CBox& target) {
        if (!pose.visible())
            return {};
        const auto   corners = poseCorners(pose, source, frame, target);
        const double minX    = std::min({corners[0].x, corners[1].x, corners[2].x, corners[3].x});
        const double maxX    = std::max({corners[0].x, corners[1].x, corners[2].x, corners[3].x});
        const double minY    = std::min(corners[0].y, corners[2].y);
        const double maxY    = std::max(corners[0].y, corners[2].y);
        return {minX, minY, maxX - minX, maxY - minY};
    }

    double maxCornerTravelPx(const SGeniePose& poseA, const SGeniePose& poseB, const CBox& source, const CBox& frame, const CBox& target, double scale) {
        const auto cornersA = poseCorners(poseA, source, frame, target);
        const auto cornersB = poseCorners(poseB, source, frame, target);
        double     best     = 0.0;
        for (size_t i = 0; i < cornersA.size(); ++i) {
            const Vector2D d = (cornersA[i] - cornersB[i]) * scale;
            best             = std::max(best, std::hypot(d.x, d.y));
        }
        return best;
    }

    CBox appendMesh(std::vector<SMeshRenderVertex>& out, const SGeniePose& pose, const CBox& source, const CBox& frame, const CBox& target, const CBox& snapBox,
                    const Vector2D& output) {
        if (!pose.visible())
            return {};

        // Horizontal UV mapping is reconstructed analytically per pixel in surface.frag (SH_FEAT_GENIE_WARP),
        // so a single column of horizontal strips has mathematically zero affine trapezoid Z-distortion.
        constexpr int    STRIPS         = 24;
        constexpr double SILHOUETTE_PAD = 2.0; // encloses max cosine-chord sagitta across 24 strips; clipped smoothly by genieEdgeA
        const double     INV_OX         = 1.0 / output.x;
        const double     INV_OY         = 1.0 / output.y;
        const double     INV_SH         = 1.0 / std::max(1.0, snapBox.h);
        const double     colT0          = (source.x - frame.x) / frame.w;
        const double     colT1          = (source.x + source.w - frame.x) / frame.w;

        struct SRow {
            double x0, x1, yPos, vUv;
        };
        std::array<SRow, STRIPS + 1> rows{};
        for (int r = 0; r <= STRIPS; ++r) {
            const double Y = std::lerp(pose.visY0, pose.visY1, sc<double>(r) / STRIPS);
            const auto   E = rowEdges(pose, frame, target, Y);
            rows[r]        = {
                .x0   = std::lerp(E.left, E.right, colT0) - SILHOUETTE_PAD,
                .x1   = std::lerp(E.left, E.right, colT1) + SILHOUETTE_PAD,
                .yPos = E.screenY * INV_OY,
                .vUv  = (Y - snapBox.y) * INV_SH,
            };
        }

        const auto vertex = [&](double screenX, const SRow& row) -> SMeshRenderVertex {
            const float sx = sc<float>(screenX * INV_OX);
            return {sx, sc<float>(row.yPos), sx, sc<float>(row.vUv)};
        };

        out.reserve(out.size() + sc<size_t>(STRIPS) * 6);
        for (int r = 0; r < STRIPS; ++r) {
            const auto P00 = vertex(rows[r].x0, rows[r]);
            const auto P01 = vertex(rows[r + 1].x0, rows[r + 1]);
            const auto P10 = vertex(rows[r].x1, rows[r]);
            const auto P11 = vertex(rows[r + 1].x1, rows[r + 1]);
            out.push_back(P00);
            out.push_back(P01);
            out.push_back(P10);
            out.push_back(P10);
            out.push_back(P01);
            out.push_back(P11);
        }

        const auto&  top  = rows.front();
        const auto&  bot  = rows.back();
        const double minX = std::min(top.x0, bot.x0);
        const double maxX = std::max(top.x1, bot.x1);
        const double minY = pose.screenY(pose.visY0);
        const double maxY = pose.screenY(pose.visY1);
        return {minX, minY, maxX - minX, maxY - minY};
    }

    Render::GL::CHyprOpenGLImpl::STextureRenderData::SGenieWarpData computeGenieWarp(const SGeniePose& pose, const CBox& source, const CBox& frame, const CBox& target,
                                                                                     const CBox& snapBox, const Vector2D& output) {
        const double invOx   = 1.0 / std::max(1.0, output.x);
        const double invSpan = 1.0 / std::max(1.0, pose.funnelSpan);
        const double baseY   = pose.topFrameY + (snapBox.y - pose.frameY) * pose.yScale;
        const double sSlope  = (pose.downward ? 1.0 : -1.0) * (snapBox.h * pose.yScale) * invSpan;
        const double sOffset = (pose.downward ? (baseY - pose.funnelOrigin) : (pose.funnelOrigin - baseY)) * invSpan;
        return {
            .enabled   = true,
            .sSlope    = sc<float>(sSlope),
            .sOffset   = sc<float>(sOffset),
            .bend      = sc<float>(pose.bend),
            .frameX0   = sc<float>(frame.x * invOx),
            .frameX1   = sc<float>((frame.x + frame.w) * invOx),
            .targetX0  = sc<float>(target.x * invOx),
            .targetX1  = sc<float>((target.x + target.w) * invOx),
            .boundU0   = sc<float>(source.x * invOx),
            .boundU1   = sc<float>((source.x + source.w) * invOx),
            .snapU0    = sc<float>(snapBox.x * invOx),
            .snapUInvW = sc<float>(output.x / std::max(1.0, snapBox.w)),
        };
    }

    CRegion computeGenieOpaqueRegion(const SGeniePose& pose, const CBox& opaqueBox, const CBox& frame, const CBox& target, const CBox& snapBox, const Vector2D& output,
                                     const Render::GL::CHyprOpenGLImpl::STextureRenderData::SGenieBlurData& genieBlur) {
        if (opaqueBox.empty() || !pose.visible() || pose.yScale <= 0.05 || frame.w <= 1.0)
            return {};

        const double padX = genieBlur.enabled ? (0.55 * (std::abs(genieBlur.velX) + std::abs(genieBlur.velXPinch)) * snapBox.w + 8.0) : 4.0;
        const double padY = genieBlur.enabled ? (0.55 * std::abs(genieBlur.velY) * snapBox.h + 8.0) : 4.0;
        const double sx0  = opaqueBox.x + padX;
        const double sx1  = opaqueBox.x + opaqueBox.w - padX;
        const double sy0  = std::max(pose.visY0 + 2.0, opaqueBox.y + padY);
        const double sy1  = std::min(pose.visY1 - 2.0, opaqueBox.y + opaqueBox.h - padY);
        if (sx1 <= sx0 + 16.0 || sy1 <= sy0 + 8.0)
            return {};

        const double colT0 = (sx0 - frame.x) / frame.w;
        const double colT1 = (sx1 - frame.x) / frame.w;
        if (colT0 < 0.0 || colT1 > 1.0 || colT1 <= colT0)
            return {};

        constexpr int BANDS = 4;
        CRegion       out;
        const CBox    outBounds{0.0, 0.0, output.x, output.y};
        for (int b = 0; b < BANDS; ++b) {
            const double yA = std::lerp(sy0, sy1, sc<double>(b) / BANDS);
            const double yM = std::lerp(sy0, sy1, (sc<double>(b) + 0.5) / BANDS);
            const double yB = std::lerp(sy0, sy1, sc<double>(b + 1) / BANDS);
            const auto   eA = rowEdges(pose, frame, target, yA);
            const auto   eM = rowEdges(pose, frame, target, yM);
            const auto   eB = rowEdges(pose, frame, target, yB);

            const double left  = std::ceil(std::max({std::lerp(eA.left, eA.right, colT0), std::lerp(eM.left, eM.right, colT0), std::lerp(eB.left, eB.right, colT0)})) + 2.0;
            const double right = std::floor(std::min({std::lerp(eA.left, eA.right, colT1), std::lerp(eM.left, eM.right, colT1), std::lerp(eB.left, eB.right, colT1)})) - 2.0;
            const double top   = (b == 0) ? (std::ceil(eA.screenY) + 1.0) : std::round(eA.screenY);
            const double bot   = (b == BANDS - 1) ? (std::floor(eB.screenY) - 1.0) : std::round(eB.screenY);
            if (right <= left + 8.0 || bot <= top + 2.0)
                continue;

            const CBox rect = CBox{left, top, right - left, bot - top}.intersection(outBounds);
            if (rect.w > 8.0 && rect.h > 2.0)
                out.add(rect);
        }
        return out;
    }

    class CGeniePass : public IPassElement {
      public:
        CGeniePass(SP<Render::IFramebuffer> snapshot, SP<bool> mipsReady, const SGeniePose& pose, const CBox& source, const CBox& frame, const CBox& opaqueBox, const CBox& target,
                   const CBox& snapBox, const Vector2D& output, const Render::GL::CHyprOpenGLImpl::STextureRenderData::SGenieBlurData& genieBlur, bool privateContent) :
            m_snapshot(std::move(snapshot)), m_mipsReady(std::move(mipsReady)), m_genieBlur(genieBlur), m_genieWarp(computeGenieWarp(pose, source, frame, target, snapBox, output)),
            m_private(privateContent) {
            m_bounds       = appendMesh(m_vertices, pose, source, frame, target, snapBox, output).intersection({0, 0, output.x, output.y});
            m_opaqueRegion = computeGenieOpaqueRegion(pose, opaqueBox, frame, target, snapBox, output, genieBlur);
        }

        std::vector<UP<IPassElement>> draw(Render::CRenderContext& ctx) override {
            const auto GL      = Render::renderer()->glBackend();
            const auto MONITOR = ctx.m_data.pMonitor.lock();
            if (!GL || !MONITOR || m_bounds.empty() || m_vertices.empty() || !ctx.shouldRenderContent(m_private))
                return {};
            const CBox BOX{0, 0, MONITOR->m_transformedSize.x, MONITOR->m_transformedSize.y};
            const CBox PHYS_BOUNDS     = m_bounds.copy().scale(MONITOR->m_scale).expand(4).round().intersection(BOX);
            CRegion    compositeDamage = ctx.m_data.damage.copy();
            compositeDamage.intersect(PHYS_BOUNDS);
            if (compositeDamage.empty())
                return {};

            if (m_mipsReady && !*m_mipsReady) {
                if (const auto TEX = m_snapshot->getTexture(); TEX && TEX->m_type != Render::TEXTURE_EXTERNAL && TEX->m_texID != 0 && TEX->minFilter != GL_LINEAR_MIPMAP_NEAREST) {
                    TEX->bind();
                    // Cap mip chain to level 5 (down to ~60px on 1080p): Genie never samples levels 6..10.
                    TEX->setTexParameter(GL_TEXTURE_MAX_LEVEL, 5);
                    glGenerateMipmap(GL_TEXTURE_2D);
                    TEX->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
                    TEX->minFilter = GL_LINEAR_MIPMAP_NEAREST;
                }
                *m_mipsReady = true;
            }

            CRegion opaqueDmg;
            if (!m_opaqueRegion.empty()) {
                const double scale = MONITOR->m_scale;
                m_opaqueRegion.forEachRect([&](const auto& r) {
                    const CBox pb = CBox{sc<double>(r.x1), sc<double>(r.y1), sc<double>(r.x2 - r.x1), sc<double>(r.y2 - r.y1)}.scale(scale).round();
                    if (pb.w > 0.0 && pb.h > 0.0)
                        opaqueDmg.add(pb);
                });
                opaqueDmg.intersect(compositeDamage);
            }

            GL->renderTextureMesh(ctx, m_snapshot->getTexture(), BOX, m_vertices,
                                  {.damage       = &compositeDamage,
                                   .opaqueDamage = opaqueDmg.empty() ? nullptr : &opaqueDmg,
                                   .allowDim     = false,
                                   .genieBlur    = m_genieBlur,
                                   .genieWarp    = m_genieWarp});
            return {};
        }

        bool needsLiveBlur(Render::CRenderContext&) override {
            return false;
        }
        bool needsPrecomputeBlur(Render::CRenderContext&) override {
            return false;
        }
        const char* passName() override {
            return "CGeniePass";
        }
        ePassElementType type() override {
            return EK_CUSTOM;
        }
        std::optional<CBox> boundingBox(Render::CRenderContext&) override {
            return m_bounds;
        }
        CRegion opaqueRegion(Render::CRenderContext&) override {
            return m_opaqueRegion;
        }

      private:
        SP<Render::IFramebuffer>                                        m_snapshot;
        SP<bool>                                                        m_mipsReady;
        CBox                                                            m_bounds;
        CRegion                                                         m_opaqueRegion;
        std::vector<SMeshRenderVertex>                                  m_vertices;
        Render::GL::CHyprOpenGLImpl::STextureRenderData::SGenieBlurData m_genieBlur;
        Render::GL::CHyprOpenGLImpl::STextureRenderData::SGenieWarpData m_genieWarp;
        bool                                                            m_private;
    };
}

UP<CGenie> CGenie::capture(PHLWINDOW window, const CBox& target, float from, SP<Render::IFramebuffer> provided) {
    const auto  MONITOR = window ? window->m_monitor.lock() : nullptr;
    const char* WHY     = !MONITOR                          ? "window has no monitor" :
        !Style::motionEnabled()                             ? "window motion is off" :
        !Render::renderer()->glBackend()                    ? "no GL backend" :
        window->m_ruleApplicator->noAnim().valueOrDefault() ? "noanim rule" :
                                                              nullptr;
    if (WHY) {
        LOG(Log::DEBUG, "[titlebar] genie capture refused: {}", WHY);
        return nullptr;
    }
    const auto BOX = target.intersection({0, 0, MONITOR->m_size.x, MONITOR->m_size.y});
    if (BOX.empty()) {
        LOG(Log::DEBUG, "[titlebar] genie capture refused: target box {}x{}+{}+{} is outside the monitor", target.w, target.h, target.x, target.y);
        return nullptr;
    }
    const auto SNAPSHOT = provided ? provided : Render::renderer()->makeSnapshotFB(window);
    if (!SNAPSHOT || !SNAPSHOT->isAllocated()) {
        LOG(Log::DEBUG, "[titlebar] genie capture refused: snapshot not allocated");
        return nullptr;
    }
    auto effect = UP<CGenie>(new CGenie(window, BOX, SNAPSHOT, from));
    if (effect->m_source.empty() || effect->m_frame.empty()) {
        LOG(Log::DEBUG, "[titlebar] genie capture refused: empty {} (source {}x{}, frame {}x{})", effect->m_source.empty() ? "source" : "frame", effect->m_source.w,
            effect->m_source.h, effect->m_frame.w, effect->m_frame.h);
        return nullptr;
    }
    return effect;
}

CGenie::CGenie(PHLWINDOW window, const CBox& target, SP<Render::IFramebuffer> snapshot, float from) :
    m_window(window), m_monitor(window->m_monitor), m_workspace(window->m_workspace), m_target(target), m_snapshot(snapshot),
    m_private(window->m_ruleApplicator->noScreenShare().valueOrDefault()) {
    const auto MONITOR = monitor();
    m_source           = window->getFullWindowBoundingBox().translate(-MONITOR->m_position).intersection({0, 0, MONITOR->m_size.x, MONITOR->m_size.y});
    m_frame            = window->getWindowBoxUnified(Desktop::View::RESERVED_EXTENTS).translate(-MONITOR->m_position);
    if (window->presentation().opaque()) {
        if (const auto SURF_BOX = window->surfaceLogicalBox(); SURF_BOX.has_value() && !SURF_BOX->empty()) {
            const double pad = std::ceil(sc<double>(window->presentation().rounding().max())) + 3.0;
            CBox         ob  = SURF_BOX->copy().translate(-MONITOR->m_position);
            if (ob.w > 2.0 * pad && ob.h > 2.0 * pad) {
                ob.x += pad;
                ob.y += pad;
                ob.w -= 2.0 * pad;
                ob.h -= 2.0 * pad;
                m_opaqueBox = ob.intersection({0, 0, MONITOR->m_size.x, MONITOR->m_size.y});
            }
        }
    }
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
    const float CURRENT = m_progress->value();
    const auto  curPose = computePose(m_source, m_frame, m_target, CURRENT);
    if (!curPose.visible())
        return;

    const auto W       = m_window.lock();
    const CBox SNAPBOX = (m_snapshot && m_snapshot->m_snapshotLogicalBox && m_snapshot->m_snapshotLogicalBox->w > 0.0 && m_snapshot->m_snapshotLogicalBox->h > 0.0) ?
        *m_snapshot->m_snapshotLogicalBox :
        CBox{0.0, 0.0, MONITOR->m_size.x, MONITOR->m_size.y};
    Render::GL::CHyprOpenGLImpl::STextureRenderData::SGenieBlurData genieBlur;
    if (m_config && Style::minimizeExposure() > 0 && MONITOR->m_size.x > 0.0 && MONITOR->m_size.y > 0.0 && SNAPBOX.w > 0.0 && SNAPBOX.h > 0.0) {
        const auto  CURVE   = Animation::mgr()->getBezier(m_progress->getBezierName());
        const float DUR_MS  = std::max(1.F, m_config->internalSpeed * 100.F);
        const float PHASE   = std::clamp(m_progress->getPercent() + Animation::mgr()->presentationLeadMsFor(MONITOR) / DUR_MS, 0.F, 1.F);
        const float SHUTTER = sc<float>(Style::minimizeExposure()) / DUR_MS;
        const float LO = std::min(m_from, CURRENT), HI = std::max(m_from, CURRENT);
        const auto  sampleAt = [&](float t) {
            const float CLAMPED = std::clamp(t, 0.F, 1.F);
            const float VALUE   = std::lerp(m_from, m_progress->goal(), CURVE ? CURVE->getYForPoint(CLAMPED) : CLAMPED);
            return std::clamp(VALUE, LO, HI);
        };
        const float  EARLIEST = sampleAt(PHASE - SHUTTER);
        const auto   earPose  = computePose(m_source, m_frame, m_target, EARLIEST);
        const double TRAIL_PX = maxCornerTravelPx(curPose, earPose, m_source, m_frame, m_target, MONITOR->m_scale);
        if (TRAIL_PX >= 3.0) {
            const double maxY      = 56.0 / SNAPBOX.h;
            const double maxX      = 40.0 / SNAPBOX.w;
            const double sampleY   = std::lerp(curPose.visY0, curPose.visY1, curPose.downward ? 0.85 : 0.15);
            const auto   rowCur    = rowEdges(curPose, m_frame, m_target, sampleY);
            const auto   rowEar    = rowEdges(earPose, m_frame, m_target, sampleY);
            const double velY      = std::clamp((rowCur.screenY - rowEar.screenY) / SNAPBOX.h, -maxY, maxY);
            const double midCur    = 0.5 * (rowCur.left + rowCur.right);
            const double midEar    = 0.5 * (rowEar.left + rowEar.right);
            const double halfCur   = std::max(8.0, 0.5 * (rowCur.right - rowCur.left));
            const double halfEar   = std::max(8.0, 0.5 * (rowEar.right - rowEar.left));
            const double xScale    = std::clamp(m_frame.w / (2.0 * halfCur), 1.0, 3.0);
            const double velX      = std::clamp((midCur - midEar) * xScale / SNAPBOX.w, -maxX, maxX);
            const double velXPinch = std::clamp((halfCur - halfEar) * xScale / SNAPBOX.w, -maxX, maxX);

            genieBlur.enabled   = true;
            genieBlur.uvRect    = {(m_source.x - SNAPBOX.x) / SNAPBOX.w, (m_source.y - SNAPBOX.y) / SNAPBOX.h, m_source.w / SNAPBOX.w, m_source.h / SNAPBOX.h};
            genieBlur.velY      = sc<float>(velY);
            genieBlur.velX      = sc<float>(velX);
            genieBlur.velXPinch = sc<float>(velXPinch);
        }
    }
    Render::IHyprRenderer::addPassElement(ctx,
                                          makeUnique<CGeniePass>(m_snapshot, m_mipsReady, curPose, m_source, m_frame, m_opaqueBox, m_target, SNAPBOX, MONITOR->m_size, genieBlur,
                                                                 m_private || (W && W->m_ruleApplicator->noScreenShare().valueOrDefault())));
}

CBox CGenie::currentBounds() const {
    const auto MONITOR = monitor();
    if (!MONITOR || !m_progress)
        return {};
    const auto pose = computePose(m_source, m_frame, m_target, m_progress->value());
    return poseBounds(pose, m_source, m_frame, m_target).intersection({0, 0, MONITOR->m_size.x, MONITOR->m_size.y});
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

void CGenie::clearPass() {
    if (!Render::renderer())
        return;
    auto& ctx = Render::renderer()->context();
    ctx.m_pass.removeAllOfType("CGeniePass");
    if (ctx.m_currentPass && ctx.m_currentPass != &ctx.m_pass)
        ctx.m_currentPass->removeAllOfType("CGeniePass");
}
