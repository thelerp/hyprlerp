#include "TitleBar.hpp"
#include "AppColor.hpp"
#include "ClippedPass.hpp"
#include "DecorStyle.hpp"
#include "Hugeicons.hpp"

#include "../../../debug/log/Logger.hpp"
#include "../../../desktop/rule/windowRule/WindowRuleApplicator.hpp"
#include "../../../desktop/state/FocusState.hpp"
#include "../../../desktop/view/window/Window.hpp"
#include "../../../desktop/view/window/WindowPresentation.hpp"
#include "../../../managers/SessionLockManager.hpp"
#include "../../../managers/fullscreen/FullscreenController.hpp"
#include "../../../output/Monitor.hpp"
#include "../../../protocols/core/Compositor.hpp"
#include "../../../workspace/HLWorkspace.hpp"
#include "../../Renderer.hpp"
#include "../../pass/RectPassElement.hpp"
#include "../../pass/TexPassElement.hpp"

#include <cairo/cairo.h>
#include <hyprgraphics/image/Image.hpp>

#include <algorithm>
#include <cmath>
#include <deque>
#include <format>
#include <utility>

using namespace TitleBarDecor;

namespace {
    constexpr auto    IDLE_RESET          = std::chrono::milliseconds(200);
    constexpr auto    SPAM_COOLDOWN       = std::chrono::milliseconds(120);
    constexpr auto    SETTLE_WINDOW       = std::chrono::milliseconds(1500);
    constexpr auto    STAGGER_DELAY       = std::chrono::milliseconds(16);
    constexpr uint8_t FAST_STREAK         = 3;
    constexpr uint8_t NULL_STREAK         = 10;
    constexpr size_t  MAX_TRACKED_COMMITS = 64;

    bool sameColor(const CHyprColor& a, const CHyprColor& b) {
        constexpr float EPS = 0.004F;
        return std::abs(a.r - b.r) <= EPS && std::abs(a.g - b.g) <= EPS && std::abs(a.b - b.b) <= EPS;
    }

    struct SCommitTracker {
        std::deque<std::pair<WP<SSurfaceState>, bool>> pending;
        uint64_t                                       lastCommitSerial = 0;
    };

    bool isFocused(const PHLWINDOW& w) {
        return w && Desktop::focusState() && Desktop::focusState()->window() == w;
    }

    bool windowCornerOpaque(const PHLWINDOW& w, float drawAlpha, const Render::SWindowRenderPresentation& presentation, const CBox& cornerInWindow) {
        if (!w || drawAlpha < 0.99F || w->presentation().alphaTotal() < 0.99F || presentation.workspaceAlpha < 0.99F)
            return false;
        const auto surf = w->wlSurface();
        const auto res  = w->resource();
        if (!surf || !res || !res->m_current.texture)
            return false;
        if (surf->m_alphaModifier < 0.99F || surf->m_overallOpacity < 0.99F)
            return false;
        if (w->m_ruleApplicator->opaque().valueOrDefault() || res->m_current.texture->m_opaque)
            return true;
        if (w->backend().isX11() || res->m_current.opaque.empty() || res->m_current.size.x <= 0 || res->m_current.size.y <= 0)
            return false;
        const CBox srcBox = w->clientGeometryCrop().value_or(CBox{{}, res->m_current.size});
        const CBox corner = cornerInWindow.copy().translate(srcBox.pos()).intersection(srcBox);
        if (corner.empty())
            return false;
        return CRegion{corner}.subtract(res->m_current.opaque).empty();
    }

    CHyprColor withAlpha(CHyprColor color, float a) {
        color.a *= a;
        return color;
    }

    CHyprColor mix(const CHyprColor& from, const CHyprColor& to, float t) {
        return {
            sc<float>(from.r + (to.r - from.r) * t),
            sc<float>(from.g + (to.g - from.g) * t),
            sc<float>(from.b + (to.b - from.b) * t),
            sc<float>(from.a + (to.a - from.a) * t),
        };
    }

    std::string colorKey(const CHyprColor& color) {
        return std::format("{:.3f},{:.3f},{:.3f}", color.r, color.g, color.b);
    }

    CBox centeredSquare(const CBox& box, int size) {
        return {std::round(box.middle().x - size * 0.5), std::round(box.middle().y - size * 0.5), sc<double>(size), sc<double>(size)};
    }

    void glassDisc(Render::CRenderContext& ctx, const CBox& box, const CBox& clip, const CHyprColor& tint, bool active, float scale, float alpha) {
        if (alpha <= 0 || !hasState())
            return;
        const int    size     = std::max(1, sc<int>(std::round(Style::button() * scale)));
        const double shadowY  = 0.9 * scale;
        const int    pad      = std::max(2, sc<int>(std::ceil(std::max(size / 5.0, shadowY + 1.0))));
        const int    dim      = size + 2 * pad;
        bool         inserted = false;
        auto&        texture  = state().cacheSlot(std::format("glass:{}:{:.2f}:{}:{}", size, scale, active, colorKey(tint)), inserted);
        if (inserted) {
            auto*        surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, dim, dim);
            auto*        cr      = cairo_create(surface);
            const double center  = dim / 2.0;
            const double radius  = std::max(1.0, size / 2.0 - 0.65 * scale);

            auto* shadow = cairo_pattern_create_radial(center, center + shadowY, radius * 0.65, center, center + shadowY, radius + pad);
            cairo_pattern_add_color_stop_rgba(shadow, 0, 0, 0, 0, active ? 0.23 : 0.13);
            cairo_pattern_add_color_stop_rgba(shadow, 1, 0, 0, 0, 0);
            cairo_set_source(cr, shadow);
            cairo_arc(cr, center, center + shadowY, radius + pad, 0, 2 * M_PI);
            cairo_fill(cr);
            cairo_pattern_destroy(shadow);

            cairo_arc(cr, center, center, radius, 0, 2 * M_PI);
            cairo_clip(cr);
            auto* face = cairo_pattern_create_linear(0, center - radius, 0, center + radius);
            cairo_pattern_add_color_stop_rgba(face, 0, std::min(1.0, tint.r * 0.64 + 0.36), std::min(1.0, tint.g * 0.64 + 0.36), std::min(1.0, tint.b * 0.64 + 0.36),
                                              active ? 0.96 : 0.62);
            cairo_pattern_add_color_stop_rgba(face, 0.48, tint.r, tint.g, tint.b, active ? 0.94 : 0.48);
            cairo_pattern_add_color_stop_rgba(face, 1, tint.r * 0.78, tint.g * 0.78, tint.b * 0.78, active ? 0.96 : 0.55);
            cairo_rectangle(cr, 0, 0, dim, dim);
            cairo_set_source(cr, face);
            cairo_fill(cr);
            cairo_pattern_destroy(face);
            cairo_reset_clip(cr);

            cairo_arc(cr, center, center, radius, 0, 2 * M_PI);
            cairo_set_line_width(cr, std::max(0.8 * scale, size * 0.065));
            cairo_set_source_rgba(cr, active ? tint.r * 0.52 : 0.57, active ? tint.g * 0.52 : 0.57, active ? tint.b * 0.52 : 0.60, active ? 0.49 : 0.26);
            cairo_stroke(cr);
            cairo_surface_flush(surface);
            texture = g_pHyprRenderer->createTexture(surface);
            cairo_destroy(cr);
            cairo_surface_destroy(surface);
        }
        if (!texture)
            return;
        CTexPassElement::SRenderData disc;
        disc.tex     = texture;
        disc.box     = centeredSquare(box, dim);
        disc.clipBox = clip;
        disc.a       = alpha;
        g_pHyprRenderer->addPassElement(ctx, clippedPass(ctx, disc));
    }

    void liquidButton(Render::CRenderContext& ctx, const CBox& box, const CBox& clip, const CHyprColor& bar, const CHyprColor& button, float scale, float alpha, float lit) {
        const CHyprColor inactive = Style::isLight(bar) ? CHyprColor{0.96, 0.96, 0.98, 1} : CHyprColor{0.43, 0.43, 0.46, 1};
        glassDisc(ctx, box, clip, inactive, false, scale, alpha * (1 - lit));
        glassDisc(ctx, box, clip, button, true, scale, alpha * lit);
    }

    void flatButton(Render::CRenderContext& ctx, const CBox& box, const CBox& clip, const CHyprColor& ink, const CHyprColor& button, float scale, float alpha, float lit) {
        const int size = std::max(1, sc<int>(std::round(Style::button() * scale)));
        CRectPassElement::SRectData data;
        data.box     = centeredSquare(box, size);
        data.clipBox = clip;
        data.color   = withAlpha(mix(withAlpha(ink, 0.2F), button, lit), alpha);
        data.round   = std::round(size / 2.0);
        g_pHyprRenderer->addPassElement(ctx, clippedPass(ctx, data));
    }
}

std::chrono::milliseconds CTitleBar::remainingCooldown(std::chrono::steady_clock::time_point now) const {
    const bool throttled = isFocused(m_window.lock()) ? (m_nullStreak >= NULL_STREAK) : (m_unchangedStreak >= FAST_STREAK);
    if (!throttled || m_sampled == std::chrono::steady_clock::time_point{} || (now - m_sampled) >= IDLE_RESET)
        return std::chrono::milliseconds(0);
    const auto since = now - m_sampled;
    if (since >= SPAM_COOLDOWN)
        return std::chrono::milliseconds(0);
    return std::chrono::duration_cast<std::chrono::milliseconds>(SPAM_COOLDOWN - since) + std::chrono::milliseconds(1);
}

void CTitleBar::resample() {
    m_sampleDue = true;
    // Dirty visible bars on commit so the color matches the app on the same frame.
    if (shown() && remainingCooldown(std::chrono::steady_clock::now()).count() == 0)
        damageEntire();
}

void CTitleBar::retry() {
    if (m_sampleDue && shown())
        damageEntire();
}

void CTitleBar::sample(bool opening) {
    if (!m_sampleDue || !hasState())
        return;

    auto&      st  = state();
    const auto now = std::chrono::steady_clock::now();
    if (m_sampled != std::chrono::steady_clock::time_point{} && (now - m_sampled) >= IDLE_RESET) {
        m_unchangedStreak = 0;
        m_nullStreak      = 0;
    }

    if (!opening) {
        const auto wait = remainingCooldown(now);
        if (wait.count() > 0) {
            st.scheduleResample(now, wait);
            return;
        }
    }

    const auto w = m_window.lock();
    if (!isFocused(w) && st.sampledThisFrame) {
        st.scheduleResample(now, STAGGER_DELAY);
        return;
    }

    st.sampledThisFrame = true;
    m_sampleDue         = false;
    m_sampled           = now;
    if (const auto read = AppColor::top(w)) {
        const bool changed = !m_appColor.has_value() || !sameColor(*read, *m_appColor);
        m_unchangedStreak  = changed ? 0 : std::min<uint8_t>(m_unchangedStreak + 1, FAST_STREAK);
        m_nullStreak       = 0;
        m_appColor         = read;
    } else {
        m_unchangedStreak = std::min<uint8_t>(m_unchangedStreak + 1, FAST_STREAK);
        m_nullStreak      = std::min<uint8_t>(m_nullStreak + 1, NULL_STREAK);
    }
    if ((now - m_created) < SETTLE_WINDOW || m_commits.empty())
        listen();
}

void CTitleBar::listen() {
    m_commits.clear();
    const auto w    = m_window.lock();
    const auto root = w ? w->resource() : nullptr;
    if (!root)
        return;
    root->breadthfirst(
        [this](SP<CWLSurfaceResource> surface, const Vector2D& offset, void*) {
            auto                         tracker = makeShared<SCommitTracker>();
            const WP<CWLSurfaceResource> surfRef = surface;
            tracker->lastCommitSerial            = surface->commitSerial();

            m_commits.emplace_back(surface->m_events.stateCommit.listen([this, surfRef, offset, tracker](WP<SSurfaceState> state) {
                const auto surface = surfRef.lock();
                if (!state || !surface || state->rejected)
                    return;
                const auto& u = state->updated.bits;
                if (!u.buffer && !u.damage && !u.viewport && !u.scale && !u.transform && !u.offset)
                    return;

                const bool touches = !m_appColor.has_value() || AppColor::commitTouchesTop(m_window.lock(), surface, offset, *state);
                while (!tracker->pending.empty() && !tracker->pending.front().first)
                    tracker->pending.pop_front();
                if (tracker->pending.size() >= MAX_TRACKED_COMMITS)
                    tracker->pending.pop_front();
                tracker->pending.emplace_back(state, touches);
            }));

            m_commits.emplace_back(surface->m_events.commit.listen([this, surfRef, tracker] {
                const auto surface = surfRef.lock();
                if (!surface)
                    return;
                const auto serial = surface->commitSerial();
                if (serial == tracker->lastCommitSerial)
                    return;
                tracker->lastCommitSerial = serial;

                while (!tracker->pending.empty() && !tracker->pending.front().first)
                    tracker->pending.pop_front();
                if (tracker->pending.empty()) {
                    resample();
                    return;
                }

                const bool touches = tracker->pending.front().second;
                tracker->pending.pop_front();
                if (!m_appColor.has_value() || touches)
                    resample();
            }));
        },
        nullptr);
}

void CTitleBar::draw(Render::CRenderContext& ctx, PHLMONITOR monitor, float const& a, const Render::SWindowRenderPresentation& presentation) {
    if (!Style::bars())
        return;
    const auto w = m_window.lock();
    if (w && Fullscreen::controller()->getFullscreenModes(w).internal != Fullscreen::FSMODE_FULLSCREEN)
        paint(ctx, monitor, a, presentation);
}

bool CTitleBar::overFullscreen(PHLMONITOR monitor) const {
    if (!Style::bars() || CSessionLockManager::locked())
        return false;
    const auto w = m_window.lock();
    return validMapped(w) && Fullscreen::controller()->getFullscreenModes(w).internal == Fullscreen::FSMODE_FULLSCREEN && w->m_monitor == monitor && w->m_workspace &&
        w->m_workspace->visible() && (m_reveal->value() > 0 || m_reveal->goal() > 0);
}

void CTitleBar::paint(Render::CRenderContext& ctx, PHLMONITOR monitor, float a, const Render::SWindowRenderPresentation& presentation) {
    const auto w    = m_window.lock();
    const bool away = !above() && m_reveal->value() <= 0;
    if (!validMapped(w) || !decorated())
        return;
    const bool opening = w->presentation().animatingIn();
    sample(opening);

    const auto color = m_appColor.value_or(Style::system());
    if (!(m_color->goal() == color)) {
        if (away || opening || m_appColor.has_value())
            m_color->setValueAndWarp(color);
        else {
            m_color->setConfig(Style::fade());
            *m_color = color;
            damageEntire();
        }
    }

    if (away)
        return;

    const float scale   = monitor->m_scale;
    const float alpha   = a * (above() ? 1.F : m_reveal->value());
    const auto  bar     = barBox();
    const auto  radii   = w->presentation().rounding();
    const float topMax  = std::max(radii.topLeft, radii.topRight);
    const auto  toLocal = [&](CBox box) {
        return box.translate(-monitor->m_position + presentation.floatingOffset + presentation.workspaceOffset - w->presentation().renderPresentation().workspaceOffset)
            .scale(scale)
            .round();
    };
    const auto clip = toLocal(bar);

    const auto shape   = toLocal({bar.x, bar.y, bar.w, Style::height() + 2 * topMax});
    const auto addRect = [&](const CBox& c) {
        CRectPassElement::SRectData data;
        data.box     = shape;
        data.clipBox = c;
        data.color   = withAlpha(m_color->value(), alpha);
        data.round   = Math::SCornerRadii{
            std::round(radii.topLeft * scale),
            std::round(radii.topRight * scale),
            0.F,
            0.F,
        };
        data.roundingPower = w->presentation().roundingPower();
        g_pHyprRenderer->addPassElement(ctx, clippedPass(ctx, data));
    };
    addRect(clip);
    if (above()) {
        if (radii.topLeft > 0.F && windowCornerOpaque(w, a, presentation, {0.0, 0.0, radii.topLeft, radii.topLeft}))
            addRect(toLocal({bar.x, bar.y + bar.h, radii.topLeft, radii.topLeft}));
        if (radii.topRight > 0.F && windowCornerOpaque(w, a, presentation, {bar.w - radii.topRight, 0.0, radii.topRight, radii.topRight}))
            addRect(toLocal({bar.x + bar.w - radii.topRight, bar.y + bar.h, radii.topRight, radii.topRight}));
    }

    const auto  ink = Style::inkOn(color);
    const float lit = std::max(m_focus->value(), m_hover->value());
    for (int i = 0; i < Style::BUTTONS; ++i) {
        const auto box = toLocal(buttonBox(i));
        switch (Style::buttons()) {
            case Style::Buttons::LIQUID: liquidButton(ctx, box, clip, color, ink.buttons[i], scale, alpha, lit); break;
            case Style::Buttons::FLAT: flatButton(ctx, box, clip, ink.text, ink.buttons[i], scale, alpha, lit); break;
        }
        if (m_hover->value() > 0)
            drawGlyph(ctx, i, box, clip, mix(ink.buttons[i], CHyprColor{0, 0, 0, 1}, 0.72F), scale, alpha * m_hover->value());
    }

    const int room = sc<int>(std::floor((bar.w - 2 * (Style::inset() + Style::BUTTONS * (Style::button() + Style::gap()))) * scale));
    if (w->metadata().title().empty() || room <= 0)
        return;
    const auto font = Style::font();
    const auto k    = std::format("{}\n{}\n{}\n{}\n{}\n{}\n{}", w->metadata().title(), scale, room, colorKey(ink.text), font.family, font.points, font.weight);
    SP<Render::ITexture> titleTex;
    for (const auto& entry : m_titleCache) {
        if (entry.tex && entry.key == k) {
            titleTex = entry.tex;
            break;
        }
    }
    if (!titleTex) {
        titleTex = g_pHyprRenderer->renderText(w->metadata().title(), ink.text, sc<int>(std::round(font.points * scale)), false, font.family, room, font.weight);
        if (titleTex) {
            m_titleCache[m_titleCacheNext] = {.tex = titleTex, .key = k};
            m_titleCacheNext               = (m_titleCacheNext + 1) % m_titleCache.size();
        }
    }
    if (!titleTex)
        return;
    const auto                           local = toLocal({bar.x, bar.y, bar.w, Style::height()});
    CTexPassElement::SRenderData title;
    title.tex     = titleTex;
    title.box     = CBox{local.middle() - titleTex->m_size / 2, titleTex->m_size}.round();
    title.clipBox = clip;
    title.a       = alpha * (0.5F + 0.5F * m_focus->value());
    g_pHyprRenderer->addPassElement(ctx, clippedPass(ctx, title));
}

void CTitleBar::drawGlyph(Render::CRenderContext& ctx, int button, const CBox& box, const CBox& clip, const CHyprColor& color, float scale, float alpha) {
    if (!hasState())
        return;
    const int size     = std::max(1, sc<int>(std::round(Style::button() * scale)));
    const int glyph    = std::max(1, sc<int>(std::round(size * Style::glyphScale())));
    bool      inserted = false;
    auto&     tex      = state().cacheSlot(std::format("{}:{}:{}:{}", button, size, glyph, colorKey(color)), inserted);
    if (inserted) {
        const auto          svg = Hugeicons::windowGlyphs[button];
        Hyprgraphics::CImage image(std::span<const uint8_t>{reinterpret_cast<const uint8_t*>(svg.data()), svg.size()}, Hyprgraphics::IMAGE_FORMAT_SVG, {glyph, glyph});
        const auto          mask = image.cairoSurface();
        if (!image.success() || !mask || mask->status() != CAIRO_STATUS_SUCCESS) {
            LOG(Log::ERR, "[titlebar] Could not draw Hugeicons glyph {}: {}", button, image.getError());
            return;
        }
        const auto   surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
        const auto   cr      = cairo_create(surface);
        cairo_set_source_rgba(cr, color.r, color.g, color.b, color.a);
        const double inset = (size - glyph) / 2.0;
        cairo_mask_surface(cr, mask->cairo(), inset, inset);
        const auto status = cairo_status(cr);
        cairo_surface_flush(surface);
        if (status == CAIRO_STATUS_SUCCESS)
            tex = g_pHyprRenderer->createTexture(surface);
        else
            LOG(Log::ERR, "[titlebar] Could not tint Hugeicons glyph {}: {}", button, cairo_status_to_string(status));
        cairo_destroy(cr);
        cairo_surface_destroy(surface);
    }
    if (!tex)
        return;
    CTexPassElement::SRenderData data;
    data.tex     = tex;
    data.box     = centeredSquare(box, size);
    data.clipBox = clip;
    data.a       = alpha;
    g_pHyprRenderer->addPassElement(ctx, clippedPass(ctx, data));
}
