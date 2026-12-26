#include "TitleBar.hpp"
#include "AppColor.hpp"
#include "ClippedPass.hpp"
#include "DecorStyle.hpp"
#include "Hugeicons.hpp"
#include "WindowMath.hpp"

#include "../../../debug/log/Logger.hpp"
#include "../../../desktop/rule/windowRule/WindowRuleApplicator.hpp"
#include "../../../desktop/state/FocusState.hpp"
#include "../../../desktop/view/window/Window.hpp"
#include "../../../desktop/view/window/WindowPresentation.hpp"
#include "../../../sessionLock/SessionLockManager.hpp"
#include "../../../fullscreen/FullscreenController.hpp"
#include "../../../output/Monitor.hpp"
#include "../../../protocols/core/Compositor.hpp"
#include "../../../protocols/core/Subcompositor.hpp"
#include "../../../workspace/HLWorkspace.hpp"
#include "../../BackdropHash.hpp"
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

    bool              sameColor(const CHyprColor& a, const CHyprColor& b) {
        constexpr float EPS = 0.004F;
        return std::abs(a.r - b.r) <= EPS && std::abs(a.g - b.g) <= EPS && std::abs(a.b - b.b) <= EPS;
    }

    struct SCommitTracker {
        std::deque<std::pair<WP<SSurfaceState>, bool>> pending;
        uint64_t                                       lastCommitSerial = 0;
    };

    struct SSubscribedSurface {
        WP<CWLSurfaceResource> surface;
        Vector2D               offset;
    };

    struct SListenSignature {
        uint64_t                        gen   = 0;
        bool                            dirty = false;
        std::vector<SSubscribedSurface> surfaces;
    };

    std::unordered_map<const CTitleBar*, SListenSignature> g_listenSignatures;
    uint64_t                                               g_nextListenGen = 0;

    struct SListenSignatureGuard {
        const CTitleBar* owner = nullptr;
        uint64_t         gen   = 0;

        SListenSignatureGuard(const CTitleBar* owner_, uint64_t gen_) : owner(owner_), gen(gen_) {}
        SListenSignatureGuard(const SListenSignatureGuard&)            = delete;
        SListenSignatureGuard& operator=(const SListenSignatureGuard&) = delete;

        ~SListenSignatureGuard() {
            if (const auto it = g_listenSignatures.find(owner); it != g_listenSignatures.end() && it->second.gen == gen)
                g_listenSignatures.erase(it);
        }
    };

    bool isFocused(const PHLWINDOW& w) {
        return w && Desktop::focusState() && Desktop::focusState()->window() == w;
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

    uint32_t quantizeColor(const CHyprColor& color) {
        const uint32_t r = sc<uint32_t>(std::clamp<int>(sc<int>(std::lround(color.r * 1000.0)), 0, 1023));
        const uint32_t g = sc<uint32_t>(std::clamp<int>(sc<int>(std::lround(color.g * 1000.0)), 0, 1023));
        const uint32_t b = sc<uint32_t>(std::clamp<int>(sc<int>(std::lround(color.b * 1000.0)), 0, 1023));
        return r | (g << 10) | (b << 20);
    }

    CBox centeredSquare(const CBox& box, int size) {
        return {std::round(box.middle().x - size * 0.5), std::round(box.middle().y - size * 0.5), sc<double>(size), sc<double>(size)};
    }

    void paintGlassDisc(cairo_t* cr, double cx, double cy, int size, int pad, const CHyprColor& tint, bool active, float scale) {
        const double shadowY = 0.9 * scale;
        const double radius  = std::max(1.0, size / 2.0 - 0.65 * scale);

        auto*        shadow = cairo_pattern_create_radial(cx, cy + shadowY, radius * 0.65, cx, cy + shadowY, radius + pad);
        cairo_pattern_add_color_stop_rgba(shadow, 0, 0, 0, 0, active ? 0.23 : 0.13);
        cairo_pattern_add_color_stop_rgba(shadow, 1, 0, 0, 0, 0);
        cairo_set_source(cr, shadow);
        cairo_arc(cr, cx, cy + shadowY, radius + pad, 0, 2 * M_PI);
        cairo_fill(cr);
        cairo_pattern_destroy(shadow);

        cairo_save(cr);
        cairo_arc(cr, cx, cy, radius, 0, 2 * M_PI);
        cairo_clip(cr);
        auto* face = cairo_pattern_create_linear(0, cy - radius, 0, cy + radius);
        cairo_pattern_add_color_stop_rgba(face, 0, std::min(1.0, tint.r * 0.64 + 0.36), std::min(1.0, tint.g * 0.64 + 0.36), std::min(1.0, tint.b * 0.64 + 0.36),
                                          active ? 0.96 : 0.62);
        cairo_pattern_add_color_stop_rgba(face, 0.48, tint.r, tint.g, tint.b, active ? 0.94 : 0.48);
        cairo_pattern_add_color_stop_rgba(face, 1, tint.r * 0.78, tint.g * 0.78, tint.b * 0.78, active ? 0.96 : 0.55);
        cairo_rectangle(cr, cx - radius - 1.0, cy - radius - 1.0, 2.0 * (radius + 1.0), 2.0 * (radius + 1.0));
        cairo_set_source(cr, face);
        cairo_fill(cr);
        cairo_pattern_destroy(face);
        cairo_restore(cr);

        cairo_arc(cr, cx, cy, radius, 0, 2 * M_PI);
        cairo_set_line_width(cr, std::max(0.8 * scale, size * 0.065));
        cairo_set_source_rgba(cr, active ? tint.r * 0.52 : 0.57, active ? tint.g * 0.52 : 0.57, active ? tint.b * 0.52 : 0.60, active ? 0.49 : 0.26);
        cairo_stroke(cr);
    }

    void glassDisc(Render::CRenderContext& ctx, const CBox& box, const CBox& clip, const CHyprColor& tint, bool active, float scale, float alpha) {
        if (alpha <= 0 || !hasState())
            return;
        const int            size     = std::max(1, sc<int>(std::round(Style::button() * scale)));
        const double         shadowY  = 0.9 * scale;
        const int            pad      = std::max(2, sc<int>(std::ceil(std::max(size / 5.0, shadowY + 1.0))));
        const int            dim      = size + 2 * pad;
        bool                 inserted = false;
        const SGlyphCacheKey key{
            .kind   = eGlyphKind::DISC,
            .active = sc<uint8_t>(active ? 1 : 0),
            .size   = sc<uint16_t>(std::clamp(size, 0, 65535)),
            .scaleQ = sc<uint16_t>(std::clamp<int>(sc<int>(std::lround(scale * 100.0)), 0, 65535)),
            .colors = {quantizeColor(tint), 0, 0},
        };
        auto& texture = state().cacheSlot(key, inserted);
        if (inserted) {
            auto* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, dim, dim);
            auto* cr      = cairo_create(surface);
            paintGlassDisc(cr, dim / 2.0, dim / 2.0, size, pad, tint, active, scale);
            cairo_surface_flush(surface);
            texture = Render::renderer()->createTexture(surface);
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
        Render::renderer()->addPassElement(ctx, clippedPass(ctx, disc));
    }

    void liquidButtonStrip(Render::CRenderContext& ctx, const CBox& firstSlotBox, const CBox& clip, const CHyprColor& bar, const std::array<CHyprColor, Style::BUTTONS>& buttons,
                           bool active, bool buttonsRight, float scale, float alpha) {
        if (alpha <= 0 || !hasState())
            return;
        const int               size     = std::max(1, sc<int>(std::round(Style::button() * scale)));
        const double            shadowY  = 0.9 * scale;
        const int               pad      = std::max(2, sc<int>(std::ceil(std::max(size / 5.0, shadowY + 1.0))));
        const int               dim      = size + 2 * pad;
        const int               stepPx   = std::max(1, sc<int>(std::round((Style::button() + Style::gap()) * scale)));
        const int               stripW   = dim + (Style::BUTTONS - 1) * stepPx;
        const CHyprColor        inactive = Style::isLight(bar) ? CHyprColor{0.96, 0.96, 0.98, 1} : CHyprColor{0.43, 0.43, 0.46, 1};
        std::array<uint32_t, 3> colors{};
        if (active) {
            for (int i = 0; i < Style::BUTTONS; ++i)
                colors[i] = quantizeColor(buttons[i]);
        } else {
            colors[0] = quantizeColor(inactive);
        }
        bool                 inserted = false;
        const SGlyphCacheKey key{
            .kind   = eGlyphKind::STRIP,
            .button = sc<uint8_t>(buttonsRight ? 1 : 0),
            .active = sc<uint8_t>(active ? 1 : 0),
            .size   = sc<uint16_t>(std::clamp(size, 0, 65535)),
            .glyph  = sc<uint16_t>(std::clamp(stepPx, 0, 65535)),
            .scaleQ = sc<uint16_t>(std::clamp<int>(sc<int>(std::lround(scale * 100.0)), 0, 65535)),
            .colors = colors,
        };
        auto& texture = state().cacheSlot(key, inserted);
        if (inserted) {
            auto* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, stripW, dim);
            auto* cr      = cairo_create(surface);
            for (int i = 0; i < Style::BUTTONS; ++i) {
                const int slot = WindowMath::buttonSlot(i, buttonsRight);
                paintGlassDisc(cr, dim / 2.0 + slot * stepPx, dim / 2.0, size, pad, active ? buttons[i] : inactive, active, scale);
            }
            cairo_surface_flush(surface);
            texture = Render::renderer()->createTexture(surface);
            cairo_destroy(cr);
            cairo_surface_destroy(surface);
        }
        if (!texture)
            return;
        const CBox                   anchor = centeredSquare(firstSlotBox, dim);
        CTexPassElement::SRenderData strip;
        strip.tex     = texture;
        strip.box     = {anchor.x, anchor.y, sc<double>(stripW), sc<double>(dim)};
        strip.clipBox = clip;
        strip.a       = alpha;
        Render::renderer()->addPassElement(ctx, clippedPass(ctx, strip));
    }

    void liquidButton(Render::CRenderContext& ctx, const CBox& box, const CBox& clip, const CHyprColor& bar, const CHyprColor& button, float scale, float alpha, float lit) {
        const CHyprColor inactive = Style::isLight(bar) ? CHyprColor{0.96, 0.96, 0.98, 1} : CHyprColor{0.43, 0.43, 0.46, 1};
        glassDisc(ctx, box, clip, inactive, false, scale, alpha * (1 - lit));
        glassDisc(ctx, box, clip, button, true, scale, alpha * lit);
    }

    void flatButton(Render::CRenderContext& ctx, const CBox& box, const CBox& clip, const CHyprColor& ink, const CHyprColor& button, float scale, float alpha, float lit) {
        const int                   size = std::max(1, sc<int>(std::round(Style::button() * scale)));
        CRectPassElement::SRectData data;
        data.box     = centeredSquare(box, size);
        data.clipBox = clip;
        data.color   = withAlpha(mix(withAlpha(ink, 0.2F), button, lit), alpha);
        data.round   = std::round(size / 2.0);
        Render::renderer()->addPassElement(ctx, clippedPass(ctx, data));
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
    const auto result   = AppColor::sampleAsync(w);
    if (result.status == AppColor::eSampleStatus::PENDING) {
        // Async PBO transfer is in flight; harvest next frame with zero GPU pipeline stall.
        st.scheduleResample(now, std::chrono::milliseconds(16));
        return;
    }

    m_sampleDue = false;
    m_sampled   = now;
    if (result.color) {
        const bool changed = !m_appColor.has_value() || !sameColor(*result.color, *m_appColor);
        m_unchangedStreak  = changed ? 0 : std::min<uint8_t>(m_unchangedStreak + 1, FAST_STREAK);
        m_nullStreak       = 0;
        m_appColor         = result.color;
    } else {
        m_unchangedStreak = std::min<uint8_t>(m_unchangedStreak + 1, FAST_STREAK);
        m_nullStreak      = std::min<uint8_t>(m_nullStreak + 1, NULL_STREAK);
    }
    const bool listenDirty = [&]() {
        const auto it = g_listenSignatures.find(this);
        return it != g_listenSignatures.end() && it->second.dirty;
    }();
    if ((now - m_created) < SETTLE_WINDOW || m_commits.empty() || listenDirty)
        listen();
}

void CTitleBar::listen() {
    const auto w    = m_window.lock();
    const auto root = w ? w->resource() : nullptr;
    if (!root) {
        m_commits.clear();
        return;
    }

    std::vector<SSubscribedSurface> current;
    root->breadthfirst([&](SP<CWLSurfaceResource> surface, const Vector2D& offset, void*) { current.push_back({surface, offset}); }, nullptr);

    if (!m_commits.empty()) {
        if (const auto it = g_listenSignatures.find(this); it != g_listenSignatures.end() && it->second.surfaces.size() == current.size()) {
            bool same = true;
            for (size_t i = 0; i < current.size(); ++i) {
                if (it->second.surfaces[i].surface.lock() != current[i].surface.lock() || it->second.surfaces[i].offset != current[i].offset) {
                    same = false;
                    break;
                }
            }
            if (same) {
                it->second.dirty = false;
                return;
            }
        }
    }

    m_commits.clear();

    const uint64_t gen       = ++g_nextListenGen;
    g_listenSignatures[this] = SListenSignature{
        .gen      = gen,
        .dirty    = false,
        .surfaces = current,
    };
    auto guard = makeShared<SListenSignatureGuard>(this, gen);

    for (const auto& entry : current) {
        const auto surface = entry.surface.lock();
        if (!surface)
            continue;

        auto                         tracker = makeShared<SCommitTracker>();
        const WP<CWLSurfaceResource> surfRef = surface;
        const Vector2D               offset  = entry.offset;
        tracker->lastCommitSerial            = surface->commitSerial();

        m_commits.emplace_back(surface->m_events.stateCommit.listen([this, surfRef, offset, tracker, guard](WP<SSurfaceState> state) {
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

        m_commits.emplace_back(surface->m_events.newSubsurface.listen([this, guard](SP<CWLSubsurfaceResource>) {
            if (const auto it = g_listenSignatures.find(this); it != g_listenSignatures.end() && it->second.gen == guard->gen)
                it->second.dirty = true;
            resample();
        }));
    }
}

void CTitleBar::draw(Render::CRenderContext& ctx, PHLMONITOR monitor, float const& a, const Render::SWindowRenderPresentation& presentation) {
    if (!Style::bars())
        return;
    const auto w = m_window.lock();
    if (w && Fullscreen::controller()->getFullscreenModes(w).internal != Fullscreen::FSMODE_FULLSCREEN)
        paint(ctx, monitor, a, presentation);
}

bool CTitleBar::overFullscreen(PHLMONITOR monitor) const {
    if (!Style::bars() || SessionLock::CSessionLockManager::locked())
        return false;
    const auto w = m_window.lock();
    return validMapped(w) && Fullscreen::controller()->getFullscreenModes(w).internal == Fullscreen::FSMODE_FULLSCREEN && w->m_monitor == monitor && w->m_workspace &&
        w->m_workspace->visible() && (m_reveal->value() > 0 || m_reveal->goal() > 0);
}

bool CTitleBar::supportsSubtreeCache() const {
    return true;
}

double CTitleBar::opaqueBarHeight(float windowAlpha) const {
    if (!Style::bars() || !above() || !decorated())
        return 0.0;
    const auto w = m_window.lock();
    if (!w || (Fullscreen::controller() && Fullscreen::controller()->getFullscreenModes(w).internal == Fullscreen::FSMODE_FULLSCREEN))
        return 0.0;
    const auto color = m_color ? m_color->value() : Style::system();
    if (color.a * windowAlpha < 0.999F)
        return 0.0;
    const double h = Style::height() * m_roll->value();
    return h > 0.0 ? h : 0.0;
}

bool CTitleBar::expandOpaqueCutout(PHLWINDOW window, float windowAlpha, CBox& box, Math::SCornerRadii& radii) {
    const auto bar = of(window);
    if (!bar)
        return false;
    const double barH = bar->opaqueBarHeight(windowAlpha);
    if (barH <= 0.0)
        return false;
    const auto fullRadii = window->presentation().rounding();
    if (barH < std::max(fullRadii.topLeft, fullRadii.topRight))
        return false;
    box.y -= barH;
    box.height += barH;
    radii.topLeft  = fullRadii.topLeft;
    radii.topRight = fullRadii.topRight;
    return true;
}

std::optional<uint64_t> CTitleBar::subtreeCacheHash(PHLMONITOR monitor, float a) const {
    namespace BH = Render::BackdropHash;

    if (!monitor)
        return std::nullopt;

    const auto w = m_window.lock();
    if (!validMapped(w))
        return std::nullopt;

    const bool barsEnabled = Style::bars();
    const bool isDeco      = decorated();
    const bool isFS        = Fullscreen::controller() && Fullscreen::controller()->getFullscreenModes(w).internal == Fullscreen::FSMODE_FULLSCREEN;

    uint64_t   h = 0x5449544c45424152ULL;
    BH::mix(h, (barsEnabled ? 1ULL : 0ULL) | (isDeco ? 2ULL : 0ULL) | (isFS ? 4ULL : 0ULL));

    if (!barsEnabled || !isDeco || isFS)
        return h;

    // Bypass cache whenever an app-color sample is pending so paint() runs sample() and schedules cooldown retries.
    if (m_sampleDue)
        return std::nullopt;

    const auto targetColor = m_appColor.value_or(Style::system());
    if (m_color && !(m_color->goal() == targetColor))
        return std::nullopt;

    const bool  isAbove = above();
    const float reveal  = m_reveal ? m_reveal->value() : 0.F;
    const bool  away    = !isAbove && reveal <= 0.F;
    BH::mix(h, (isAbove ? 1ULL : 0ULL) | (away ? 2ULL : 0ULL));
    if (away)
        return h;

    BH::mixFloat(h, m_roll ? m_roll->value() : 0.F);
    BH::mixFloat(h, reveal);
    BH::mixFloat(h, m_hover ? m_hover->value() : 0.F);
    BH::mixFloat(h, m_focus ? m_focus->value() : 0.F);
    BH::mixColor(h, m_color ? m_color->value() : targetColor);
    BH::mixColor(h, targetColor);
    BH::mixFloat(h, a);
    BH::mixFloat(h, monitor->m_scale);

    const auto bar = barBox();
    BH::mixDouble(h, bar.w);
    BH::mixDouble(h, bar.h);

    const auto radii = w->presentation().rounding();
    BH::mixFloat(h, radii.topLeft);
    BH::mixFloat(h, radii.topRight);
    BH::mixFloat(h, w->presentation().roundingPower());

    BH::mixDouble(h, Style::height());
    BH::mix(h, sc<uint64_t>(Style::buttons()));
    BH::mix(h, Style::buttonsRight() ? 1ULL : 0ULL);
    BH::mixDouble(h, Style::button());
    BH::mixDouble(h, Style::glyphScale());
    BH::mixDouble(h, Style::gap());
    BH::mixDouble(h, Style::inset());

    const auto ink = Style::inkOn(targetColor);
    BH::mixColor(h, ink.text);
    for (const auto& btnColor : ink.buttons)
        BH::mixColor(h, btnColor);

    BH::mixString(h, w->metadata().title());
    const auto font = Style::font();
    BH::mixString(h, font.family);
    BH::mix(h, sc<uint64_t>(font.points));
    BH::mix(h, sc<uint64_t>(font.weight));
    const bool animatingW = w->sizeAnimation() && w->sizeAnimation()->isBeingAnimated();
    BH::mix(h, animatingW ? 1ULL : 0ULL);

    return h;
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

    const float    scale       = monitor->m_scale;
    const float    alpha       = a * (above() ? 1.F : m_reveal->value());
    const auto     bar         = barBox();
    const auto     radii       = w->presentation().rounding();
    const float    topMax      = std::max(radii.topLeft, radii.topRight);
    const Vector2D localOffset = -monitor->m_position + presentation.floatingOffset + presentation.workspaceOffset - w->presentation().renderPresentation().workspaceOffset;
    const auto     toLocal     = [&](CBox box) { return box.translate(localOffset).scale(scale).round(); };
    const auto     clip        = toLocal(bar);

    const auto     shape   = toLocal({bar.x, bar.y, bar.w, Style::height() + 2 * topMax});
    const auto     addRect = [&](const CBox& c) {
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
        Render::renderer()->addPassElement(ctx, clippedPass(ctx, data));
    };
    addRect(clip);

    const auto  ink = Style::inkOn(color);
    const float lit = std::max(m_focus->value(), m_hover->value());
    if (Style::buttons() == Style::Buttons::LIQUID && m_hover->value() <= 0.001F && (lit <= 0.001F || lit >= 0.999F)) {
        const bool buttonsRight = Style::buttonsRight();
        int        firstBtn     = 0;
        for (int i = 0; i < Style::BUTTONS; ++i) {
            if (WindowMath::buttonSlot(i, buttonsRight) == 0) {
                firstBtn = i;
                break;
            }
        }
        const auto firstSlotBox = toLocal(buttonBox(firstBtn));
        liquidButtonStrip(ctx, firstSlotBox, clip, color, ink.buttons, lit >= 0.999F, buttonsRight, scale, alpha);
    } else {
        for (int i = 0; i < Style::BUTTONS; ++i) {
            const auto box = toLocal(buttonBox(i));
            switch (Style::buttons()) {
                case Style::Buttons::LIQUID: liquidButton(ctx, box, clip, color, ink.buttons[i], scale, alpha, lit); break;
                case Style::Buttons::FLAT: flatButton(ctx, box, clip, ink.text, ink.buttons[i], scale, alpha, lit); break;
            }
            if (m_hover->value() > 0)
                drawGlyph(ctx, i, box, clip, mix(ink.buttons[i], CHyprColor{0, 0, 0, 1}, 0.72F), scale, alpha * m_hover->value());
        }
    }

    const int room = sc<int>(std::floor((bar.w - 2 * (Style::inset() + Style::BUTTONS * (Style::button() + Style::gap()))) * scale));
    if (w->metadata().title().empty() || room <= 0)
        return;
    const auto&          titleStr   = w->metadata().title();
    const auto           font       = Style::font();
    const uint32_t       inkColorQ  = quantizeColor(ink.text);
    const bool           animatingW = w->sizeAnimation() && w->sizeAnimation()->isBeingAnimated();
    const int            renderRoom = animatingW ? std::max(1, (room / 16) * 16) : room;
    SP<Render::ITexture> titleTex;
    for (const auto& entry : m_titleCache) {
        if (!entry.tex || entry.colorQ != inkColorQ || entry.scale != scale || entry.fontPoints != font.points || entry.fontWeight != font.weight || entry.title != titleStr ||
            entry.fontFamily != font.family)
            continue;
        if (entry.maxWidth == renderRoom || (!entry.truncated && entry.tex->m_size.x <= sc<double>(room))) {
            titleTex = entry.tex;
            break;
        }
    }
    if (!titleTex) {
        titleTex = Render::renderer()->renderText(titleStr, ink.text, sc<int>(std::round(font.points * scale)), false, font.family, renderRoom, font.weight);
        if (titleTex) {
            // Leave a conservative margin for Pango word/grapheme ellipsization so a widening window re-renders.
            const double truncMargin       = std::max(24.0, std::round(font.points * scale * 2.0));
            const bool   truncated         = titleTex->m_size.x >= sc<double>(renderRoom) - truncMargin;
            m_titleCache[m_titleCacheNext] = {
                .tex        = titleTex,
                .title      = titleStr,
                .fontFamily = font.family,
                .scale      = scale,
                .fontPoints = font.points,
                .fontWeight = font.weight,
                .colorQ     = inkColorQ,
                .maxWidth   = renderRoom,
                .truncated  = truncated,
            };
            m_titleCacheNext = (m_titleCacheNext + 1) % m_titleCache.size();
        }
    }
    if (!titleTex)
        return;
    const auto                   local = toLocal({bar.x, bar.y, bar.w, Style::height()});
    CTexPassElement::SRenderData title;
    title.tex     = titleTex;
    title.box     = CBox{local.middle() - titleTex->m_size / 2, titleTex->m_size}.round();
    title.clipBox = clip;
    title.a       = alpha * (0.5F + 0.5F * m_focus->value());
    Render::renderer()->addPassElement(ctx, clippedPass(ctx, title));
}

void CTitleBar::drawGlyph(Render::CRenderContext& ctx, int button, const CBox& box, const CBox& clip, const CHyprColor& color, float scale, float alpha) {
    if (!hasState())
        return;
    const int            size     = std::max(1, sc<int>(std::round(Style::button() * scale)));
    const int            glyph    = std::max(1, sc<int>(std::round(size * Style::glyphScale())));
    bool                 inserted = false;
    const SGlyphCacheKey key{
        .kind   = eGlyphKind::GLYPH,
        .button = sc<uint8_t>(std::clamp(button, 0, 255)),
        .size   = sc<uint16_t>(std::clamp(size, 0, 65535)),
        .glyph  = sc<uint16_t>(std::clamp(glyph, 0, 65535)),
        .colors = {quantizeColor(color), 0, 0},
    };
    auto& tex = state().cacheSlot(key, inserted);
    if (inserted) {
        const auto           svg = Hugeicons::windowGlyphs[button];
        Hyprgraphics::CImage image(std::span<const uint8_t>{reinterpret_cast<const uint8_t*>(svg.data()), svg.size()}, Hyprgraphics::IMAGE_FORMAT_SVG, {glyph, glyph});
        const auto           mask = image.cairoSurface();
        if (!image.success() || !mask || mask->status() != CAIRO_STATUS_SUCCESS) {
            LOG(Log::ERR, "[titlebar] Could not draw Hugeicons glyph {}: {}", button, image.getError());
            return;
        }
        const auto surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
        const auto cr      = cairo_create(surface);
        cairo_set_source_rgba(cr, color.r, color.g, color.b, color.a);
        const double inset = (size - glyph) / 2.0;
        cairo_mask_surface(cr, mask->cairo(), inset, inset);
        const auto status = cairo_status(cr);
        cairo_surface_flush(surface);
        if (status == CAIRO_STATUS_SUCCESS)
            tex = Render::renderer()->createTexture(surface);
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
    Render::renderer()->addPassElement(ctx, clippedPass(ctx, data));
}
