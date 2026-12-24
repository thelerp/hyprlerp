#pragma once

#include "../IHyprWindowDecoration.hpp"
#include "../../../helpers/math/CornerRadii.hpp"
#include "../../../helpers/math/Math.hpp"
#include "../../Texture.hpp"
#include "../../../devices/IPointer.hpp"
#include "../../../event/EventBus.hpp"
#include "../../../helpers/AnimatedVariable.hpp"
#include "../../../helpers/signal/Signal.hpp"
#include "../../../eventLoop/EventLoopTimer.hpp"

#include <array>
#include <chrono>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace TitleBarDecor {
    struct STitleBarTestAccess;

    class CTitleBar : public IHyprWindowDecoration {
      public:
        friend struct STitleBarTestAccess;
        explicit CTitleBar(PHLWINDOW window);

        static bool                wanted(PHLWINDOW window);
        static bool                hiddenFor(PHLWINDOW window);
        static bool                forcedFor(PHLWINDOW window);
        static CTitleBar*          of(PHLWINDOW window);
        static bool                expandOpaqueCutout(PHLWINDOW window, float windowAlpha, CBox& box, Math::SCornerRadii& radii);

        SDecorationPositioningInfo getPositioningInfo() override;
        void                       onPositioningReply(const SDecorationPositioningReply& reply) override;
        void                       draw(Render::CRenderContext& ctx, PHLMONITOR monitor, float const& a, const Render::SWindowRenderPresentation& presentation) override;
        eDecorationType            getDecorationType() override;
        void                       updateWindow(PHLWINDOW window) override;
        void                       damageEntire() override;
        bool                       onInputOnDeco(const eInputType type, const Vector2D& pos, std::any data) override;
        eDecorationLayer           getDecorationLayer() override;
        uint64_t                   getDecorationFlags() override;
        std::string                getDisplayName() override;
        bool                       supportsSubtreeCache() const override;
        std::optional<uint64_t>    subtreeCacheHash(PHLMONITOR monitor, float alpha) const override;

        bool                       above() const;
        double                     opaqueBarHeight(float windowAlpha) const;
        bool                       onBar(const Vector2D& pos) const;
        bool                       revealsAt(const Vector2D& pos) const;
        int                        buttonAt(const Vector2D& pos) const;
        void                       reposition();
        void                       keepOnScreen();
        void                       placeUnderGrab(const Vector2D& pointer);
        void                       animate();
        bool                       overFullscreen(PHLMONITOR monitor) const;
        void                       paint(Render::CRenderContext& ctx, PHLMONITOR monitor, float alpha, const Render::SWindowRenderPresentation& presentation);
        void                       resample();
        void                       retry();

      private:
        PHLWINDOWREF                          m_window;
        bool                                  m_above       = false;
        uint64_t                              m_lastClickMs = 0;
        Vector2D                              m_lastClickPos;

        PHLANIMVAR<float>                     m_roll, m_reveal, m_hover, m_focus;
        PHLANIMVAR<CHyprColor>                m_color;

        std::optional<CHyprColor>             m_appColor;
        bool                                  m_sampleDue       = true;
        uint8_t                               m_unchangedStreak = 0;
        uint8_t                               m_nullStreak      = 0;
        std::chrono::steady_clock::time_point m_created         = std::chrono::steady_clock::now();
        std::chrono::steady_clock::time_point m_sampled;
        std::vector<CHyprSignalListener>      m_commits;

        struct STitleCacheEntry {
            SP<Render::ITexture> tex;
            std::string          title;
            std::string          fontFamily;
            float                scale      = 0.F;
            int                  fontPoints = 0;
            int                  fontWeight = 0;
            uint32_t             colorQ     = 0;
            int                  maxWidth   = 0;
            bool                 truncated  = false;
        };
        std::array<STitleCacheEntry, 2> m_titleCache;
        size_t                          m_titleCacheNext = 0;

        bool                            decorated() const;
        bool                            goesAbove() const;
        bool                            shown() const;
        CBox                            windowBox() const;
        CBox                            barBox() const;
        CBox                            edgeBox() const;
        CBox                            buttonBox(int button) const;
        void                            act(int button);
        std::chrono::milliseconds       remainingCooldown(std::chrono::steady_clock::time_point now) const;
        void                            sample(bool opening);
        void                            listen();
        void                            drawGlyph(Render::CRenderContext& ctx, int button, const CBox& box, const CBox& clip, const CHyprColor& color, float scale, float alpha);
    };

    enum class eGlyphKind : uint8_t {
        DISC  = 0,
        GLYPH = 1,
        STRIP = 2,
    };

    struct SGlyphCacheKey {
        eGlyphKind              kind   = eGlyphKind::DISC;
        uint8_t                 button = 0;
        uint8_t                 active = 0;
        uint16_t                size   = 0;
        uint16_t                glyph  = 0;
        uint16_t                scaleQ = 0;
        std::array<uint32_t, 3> colors = {};

        bool                    operator==(const SGlyphCacheKey&) const = default;
    };

    struct SGlyphCacheKeyHash {
        size_t operator()(const SGlyphCacheKey& k) const noexcept {
            auto     mix = [](uint64_t& h, uint64_t v) { h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2); };
            uint64_t h =
                sc<uint64_t>(sc<uint8_t>(k.kind)) | (sc<uint64_t>(k.button) << 8) | (sc<uint64_t>(k.active) << 16) | (sc<uint64_t>(k.size) << 24) | (sc<uint64_t>(k.glyph) << 40);
            mix(h, (sc<uint64_t>(k.scaleQ) << 32) | sc<uint64_t>(k.colors[0]));
            mix(h, (sc<uint64_t>(k.colors[1]) << 32) | sc<uint64_t>(k.colors[2]));
            return sc<size_t>(h);
        }
    };

    struct SState {
        static constexpr size_t                              MAX_GLYPH_CACHE_ENTRIES = 128;

        PHLWINDOWREF                                         hovered;
        bool                                                 overButtons = false;
        PHLWINDOWREF                                         revealed, waiting;
        Vector2D                                             pointer;
        int                                                  armed = -1;
        PHLWINDOWREF                                         dragging;
        Vector2D                                             grab;
        Vector2D                                             dragStart;
        PHLWINDOWREF                                         active;
        std::vector<uint32_t>                                held;

        SP<EventLoop::CEventLoopTimer>                       dwell, linger, resample;
        std::optional<std::chrono::steady_clock::time_point> resampleDeadline;

        // Track every decorated window, including closing ones still fading out.
        std::vector<PHLWINDOWREF>                                                    decorated;

        std::vector<std::string>                                                     hiddenFor;
        std::vector<std::string>                                                     forcedFor;
        std::unordered_map<SGlyphCacheKey, SP<Render::ITexture>, SGlyphCacheKeyHash> glyphs;
        std::vector<CHyprSignalListener>                                             listeners;

        // Per-frame AppColor glReadPixels budget (max 1 window sampled per frame).
        bool                  sampledThisFrame = false;

        void                  hover(PHLWINDOW window, bool overButtons);
        void                  reveal(PHLWINDOW window);
        void                  scheduleResample(std::chrono::steady_clock::time_point now, std::chrono::milliseconds delay);
        void                  clearGlyphCache();
        SP<Render::ITexture>& cacheSlot(const SGlyphCacheKey& key, bool& inserted);
    };

    namespace Pointer {
        void init();
        void exit();
        void resetOnLock();
        void move(const Vector2D& pos, Event::SCallbackInfo& info);
        void button(const IPointer::SButtonEvent& e, const Event::SCallbackInfo& info);
        void modeChanged(PHLWINDOW window, bool floated);
    }

    SState& state();
    bool    hasState();
}
