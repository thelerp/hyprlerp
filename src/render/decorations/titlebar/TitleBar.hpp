#pragma once

#include "../IHyprWindowDecoration.hpp"
#include "../../Texture.hpp"
#include "../../../devices/IPointer.hpp"
#include "../../../event/EventBus.hpp"
#include "../../../helpers/AnimatedVariable.hpp"
#include "../../../helpers/signal/Signal.hpp"
#include "../../../managers/eventLoop/EventLoopTimer.hpp"

#include <array>
#include <chrono>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace TitleBarDecor {
    class CTitleBar : public IHyprWindowDecoration {
      public:
        explicit CTitleBar(PHLWINDOW window);

        static bool                wanted(PHLWINDOW window);
        static bool                hiddenFor(PHLWINDOW window);
        static bool                forcedFor(PHLWINDOW window);
        static CTitleBar*      of(PHLWINDOW window);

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

        bool                       above() const;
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
            std::string          key;
        };
        std::array<STitleCacheEntry, 2>       m_titleCache;
        size_t                                m_titleCacheNext = 0;

        bool                                  decorated() const;
        bool                                  goesAbove() const;
        bool                                  shown() const;
        CBox                                  windowBox() const;
        CBox                                  barBox() const;
        CBox                                  edgeBox() const;
        CBox                                  buttonBox(int button) const;
        void                                  act(int button);
        std::chrono::milliseconds             remainingCooldown(std::chrono::steady_clock::time_point now) const;
        void                                  sample(bool opening);
        void                                  listen();
        void                                  drawGlyph(Render::CRenderContext& ctx, int button, const CBox& box, const CBox& clip, const CHyprColor& color, float scale, float alpha);
    };

    struct SState {
        static constexpr size_t MAX_GLYPH_CACHE_ENTRIES = 128;

        PHLWINDOWREF            hovered;
        bool                    overButtons = false;
        PHLWINDOWREF            revealed, waiting;
        Vector2D                pointer;
        int                     armed = -1;
        PHLWINDOWREF            dragging;
        Vector2D                grab;
        Vector2D                dragStart;
        PHLWINDOWREF            active;
        std::vector<uint32_t>   held;

        SP<CEventLoopTimer>                                  dwell, linger, resample;
        std::optional<std::chrono::steady_clock::time_point> resampleDeadline;

        // Track every decorated window, including closing ones still fading out.
        std::vector<PHLWINDOWREF>                             decorated;

        std::vector<std::string>                              hiddenFor;
        std::vector<std::string>                              forcedFor;
        std::unordered_map<std::string, SP<Render::ITexture>> glyphs;
        std::vector<CHyprSignalListener>                      listeners;

        // Per-frame AppColor glReadPixels budget (max 1 window sampled per frame).
        bool sampledThisFrame = false;

        void hover(PHLWINDOW window, bool overButtons);
        void reveal(PHLWINDOW window);
        void scheduleResample(std::chrono::steady_clock::time_point now, std::chrono::milliseconds delay);
        void clearGlyphCache();
        SP<Render::ITexture>& cacheSlot(const std::string& key, bool& inserted);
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
