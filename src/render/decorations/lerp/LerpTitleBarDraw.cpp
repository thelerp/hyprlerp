#include "LerpTitleBar.hpp"
#include "LerpAppColor.hpp"
#include "LerpClippedPass.hpp"
#include "LerpDecorStyle.hpp"
#include "LerpHugeicons.hpp"

#include "../../../debug/log/Logger.hpp"
#include "../../../desktop/view/window/Window.hpp"
#include "../../../desktop/view/window/WindowPresentation.hpp"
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
#include <format>

using namespace LerpDecor;

namespace {
    // Sample during initial map settle only, then detach commit listeners to avoid periodic glReadPixels stalls.
    constexpr auto SAMPLE_EVERY  = std::chrono::milliseconds(350);
    constexpr auto SETTLE_WINDOW = std::chrono::milliseconds(1500);
    constexpr auto STAGGER_DELAY = std::chrono::milliseconds(16);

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

    void glassDisc(Render::CRenderContext& ctx, const CBox& box, const CBox& clip, const CHyprColor& tint, bool active, float alpha) {
        if (alpha <= 0 || !hasState())
            return;
        const int size     = std::max(1, sc<int>(std::round(box.w)));
        const int pad      = std::max(2, size / 5);
        const int dim      = size + 2 * pad;
        bool      inserted = false;
        auto&     texture  = state().cacheSlot(std::format("glass:{}:{}:{}", size, active, colorKey(tint)), inserted);
        if (inserted) {
            auto*        surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, dim, dim);
            auto*        cr      = cairo_create(surface);
            const double center  = dim / 2.0, radius = size / 2.0 - 0.65;

            auto* shadow = cairo_pattern_create_radial(center, center + 0.9, radius * 0.65, center, center + 0.9, radius + pad);
            cairo_pattern_add_color_stop_rgba(shadow, 0, 0, 0, 0, active ? 0.23 : 0.13);
            cairo_pattern_add_color_stop_rgba(shadow, 1, 0, 0, 0, 0);
            cairo_set_source(cr, shadow);
            cairo_arc(cr, center, center + 0.9, radius + pad, 0, 2 * M_PI);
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
            cairo_set_line_width(cr, std::max(0.8, size * 0.065));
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
        disc.box     = {box.x - pad, box.y - pad, sc<double>(dim), sc<double>(dim)};
        disc.clipBox = clip;
        disc.a       = alpha;
        g_pHyprRenderer->addPassElement(ctx, clippedPass(ctx, disc));
    }

    void liquidButton(Render::CRenderContext& ctx, const CBox& box, const CBox& clip, const CHyprColor& bar, const CHyprColor& button, float alpha, float lit) {
        const CHyprColor inactive = Style::isLight(bar) ? CHyprColor{0.96, 0.96, 0.98, 1} : CHyprColor{0.43, 0.43, 0.46, 1};
        glassDisc(ctx, box, clip, inactive, false, alpha * (1 - lit));
        glassDisc(ctx, box, clip, button, true, alpha * lit);
    }

    void flatButton(Render::CRenderContext& ctx, const CBox& box, const CBox& clip, const CHyprColor& ink, const CHyprColor& button, float scale, float alpha, float lit) {
        CRectPassElement::SRectData data;
        data.box     = box;
        data.clipBox = clip;
        data.color   = withAlpha(mix(withAlpha(ink, 0.2F), button, lit), alpha);
        data.round   = std::round(Style::button() * scale / 2);
        g_pHyprRenderer->addPassElement(ctx, clippedPass(ctx, data));
    }
}

void CLerpTitleBar::resample() {
    m_sampleDue = true;
}

void CLerpTitleBar::retry() {
    if (m_sampleDue)
        damageEntire();
}

void CLerpTitleBar::sample(bool opening) {
    if (!m_sampleDue || !hasState())
        return;

    auto&      st    = state();
    const auto now   = std::chrono::steady_clock::now();
    const auto since = now - m_sampled;
    if (!opening && since < SAMPLE_EVERY) {
        if (st.resample && !st.resample->armed())
            st.resample->updateTimeout(std::chrono::duration_cast<Time::steady_dur>(SAMPLE_EVERY - since));
        return;
    }

    // Stagger synchronous glReadPixels to at most 1 window per frame.
    if (st.sampledThisFrame) {
        if (st.resample && !st.resample->armed())
            st.resample->updateTimeout(std::chrono::duration_cast<Time::steady_dur>(STAGGER_DELAY));
        return;
    }

    st.sampledThisFrame = true;
    m_sampleDue         = false;
    m_sampled           = now;
    if (const auto read = AppColor::top(m_window.lock()))
        m_appColor = read;
    if ((now - m_created) < SETTLE_WINDOW)
        listen();
    else
        m_commits.clear();
}

void CLerpTitleBar::listen() {
    m_commits.clear();
    const auto w = m_window.lock();
    if (!w || !w->resource())
        return;
    w->resource()->breadthfirst([this](SP<CWLSurfaceResource> surface, const Vector2D&, void*) { m_commits.emplace_back(surface->m_events.commit.listen([this] { resample(); })); },
                                nullptr);
}

void CLerpTitleBar::draw(Render::CRenderContext& ctx, PHLMONITOR monitor, float const& a, const Render::SWindowRenderPresentation& presentation) {
    if (!Style::bars())
        return;
    const auto w = m_window.lock();
    if (w && Fullscreen::controller()->getFullscreenModes(w).internal != Fullscreen::FSMODE_FULLSCREEN)
        paint(ctx, monitor, a, presentation);
}

bool CLerpTitleBar::overFullscreen(PHLMONITOR monitor) const {
    if (!Style::bars())
        return false;
    const auto w = m_window.lock();
    return validMapped(w) && Fullscreen::controller()->getFullscreenModes(w).internal == Fullscreen::FSMODE_FULLSCREEN && w->m_monitor == monitor && w->m_workspace &&
        w->m_workspace->visible() && (m_reveal->value() > 0 || m_reveal->goal() > 0);
}

void CLerpTitleBar::paint(Render::CRenderContext& ctx, PHLMONITOR monitor, float a, const Render::SWindowRenderPresentation& presentation) {
    const auto w    = m_window.lock();
    const bool away = !above() && m_reveal->value() <= 0;
    if (!validMapped(w) || !decorated())
        return;
    const bool opening = w->presentation().animatingIn();
    sample(opening);

    const auto color = m_appColor.value_or(Style::system());
    if (!(m_color->goal() == color)) {
        if (away || opening)
            m_color->setValueAndWarp(color);
        else {
            m_color->setConfig(Style::fade());
            *m_color = color;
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
        if (radii.topLeft > 0.F)
            addRect(toLocal({bar.x, bar.y + bar.h, radii.topLeft, radii.topLeft}));
        if (radii.topRight > 0.F)
            addRect(toLocal({bar.x + bar.w - radii.topRight, bar.y + bar.h, radii.topRight, radii.topRight}));
    }

    const auto  ink = Style::inkOn(color);
    const float lit = std::max(m_focus->value(), m_hover->value());
    for (int i = 0; i < Style::BUTTONS; ++i) {
        const auto box = toLocal(buttonBox(i));
        switch (Style::buttons()) {
            case Style::Buttons::LIQUID: liquidButton(ctx, box, clip, color, ink.buttons[i], alpha, lit); break;
            case Style::Buttons::FLAT: flatButton(ctx, box, clip, ink.text, ink.buttons[i], scale, alpha, lit); break;
        }
        if (m_hover->value() > 0)
            drawGlyph(ctx, i, box, clip, mix(ink.buttons[i], CHyprColor{0, 0, 0, 1}, 0.72F), alpha * m_hover->value());
    }

    const int room = sc<int>(std::floor((bar.w - 2 * (Style::inset() + Style::BUTTONS * (Style::button() + Style::gap()))) * scale));
    if (w->metadata().title().empty() || room <= 0)
        return;
    const auto font = Style::font();
    const auto k    = std::format("{}\n{}\n{}\n{}\n{}\n{}\n{}", w->metadata().title(), scale, room, colorKey(ink.text), font.family, font.points, font.weight);
    if (!m_title || k != m_titleKey) {
        m_title    = g_pHyprRenderer->renderText(w->metadata().title(), ink.text, sc<int>(std::round(font.points * scale)), false, font.family, room, font.weight);
        m_titleKey = k;
    }
    if (!m_title)
        return;
    const auto                           local = toLocal({bar.x, bar.y, bar.w, Style::height()});
    CTexPassElement::SRenderData title;
    title.tex     = m_title;
    title.box     = CBox{local.middle() - m_title->m_size / 2, m_title->m_size}.round();
    title.clipBox = clip;
    title.a       = alpha * (0.5F + 0.5F * m_focus->value());
    g_pHyprRenderer->addPassElement(ctx, clippedPass(ctx, title));
}

void CLerpTitleBar::drawGlyph(Render::CRenderContext& ctx, int button, const CBox& box, const CBox& clip, const CHyprColor& color, float alpha) {
    if (!hasState())
        return;
    const int size     = std::max(1, sc<int>(std::round(box.w)));
    const int glyph    = std::max(1, sc<int>(std::round(size * Style::glyphScale())));
    bool      inserted = false;
    auto&     tex      = state().cacheSlot(std::format("{}:{}:{}:{}", button, size, glyph, colorKey(color)), inserted);
    if (inserted) {
        const auto          svg = Hugeicons::windowGlyphs[button];
        Hyprgraphics::CImage image(std::span<const uint8_t>{reinterpret_cast<const uint8_t*>(svg.data()), svg.size()}, Hyprgraphics::IMAGE_FORMAT_SVG, {glyph, glyph});
        const auto          mask = image.cairoSurface();
        if (!image.success() || !mask || mask->status() != CAIRO_STATUS_SUCCESS) {
            LOG(Log::ERR, "[lerp-decor] Could not draw Hugeicons glyph {}: {}", button, image.getError());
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
            LOG(Log::ERR, "[lerp-decor] Could not tint Hugeicons glyph {}: {}", button, cairo_status_to_string(status));
        cairo_destroy(cr);
        cairo_surface_destroy(surface);
    }
    if (!tex)
        return;
    CTexPassElement::SRenderData data;
    data.tex     = tex;
    data.box     = CBox{box.pos(), {sc<double>(size), sc<double>(size)}};
    data.clipBox = clip;
    data.a       = alpha;
    g_pHyprRenderer->addPassElement(ctx, clippedPass(ctx, data));
}
