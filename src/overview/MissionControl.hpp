#pragma once

#include "../desktop/DesktopTypes.hpp"
#include "../devices/IKeyboard.hpp"
#include "../devices/IPointer.hpp"
#include "../helpers/AnimatedVariable.hpp"
#include "../helpers/math/CornerRadii.hpp"
#include "../helpers/memory/Memory.hpp"
#include "../helpers/signal/Signal.hpp"
#include "../helpers/time/Time.hpp"

#include <hyprutils/math/Box.hpp>
#include <hyprutils/math/Region.hpp>
#include <hyprutils/math/Vector2D.hpp>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace Render {
    class CRenderContext;
    class IFramebuffer;
    class ITexture;
}

class CMissionControl {
  public:
    enum class eMode : uint8_t {
        NONE = 0,
        MISSION,
        EXPOSE,
    };

    CMissionControl();
    ~CMissionControl() = default;

    // Lifecycle & Lua / gesture control
    bool        isActive() const;
    eMode       mode() const;
    std::string modeString() const;

    bool        begin(eMode mode);
    void        setProgress(float progress);
    void        finish(bool open);
    void        open(eMode mode);
    void        close(bool refocus = true);
    void        toggle(eMode mode);

    // Renderer integration
    struct SRedactionRect {
        Hyprutils::Math::CBox boxPx;
        Math::SCornerRadii    rounding;
        float                 roundingPower = 2.F;
        bool                  rounded       = false;
    };

    bool                               shouldRender(const PHLMONITOR& monitor) const;
    double                             currentProgress() const;
    void                               damageWindowSurface(const PHLWINDOW& window) const;
    void                               render(Render::CRenderContext& ctx, const PHLMONITOR& monitor, const Time::steady_tp& now);
    bool                               hasRenderedFrame(const PHLMONITOR& monitor) const;
    const std::vector<SRedactionRect>& renderedRedactions() const;
    void                               clearRenderedFrame(const PHLMONITOR& monitor);

    // Input integration
    bool handlesInput() const;
    bool isPointOnDock(const Hyprutils::Math::Vector2D& globalPos) const;
    bool onPointerMove(const Hyprutils::Math::Vector2D& globalPos);
    bool onPointerButton(const IPointer::SButtonEvent& e);
    bool onPointerAxis(const IPointer::SAxisEvent& e);
    bool onKeyboardKey(const IKeyboard::SKeyEvent& e, SP<IKeyboard> keyboard);

  private:
    struct SWindowCard {
        PHLWINDOWREF          window;
        Hyprutils::Math::CBox origBox;
        Hyprutils::Math::CBox targetBox;
        std::string           title;
        std::string           appId;
    };

    struct SSpaceThumb {
        PHLWORKSPACEREF          workspace;
        uint32_t                 id = 0;
        std::string              label;
        Hyprutils::Math::CBox    box; // logical monitor-local
        bool                     active = false;
        SP<Render::IFramebuffer> cacheFB;
        uint64_t                 cacheSig   = 0;
        bool                     cacheValid = false;
    };

    struct STextKey {
        std::string text;
        int         fontPx     = 0;
        uint32_t    colorRgba  = 0;
        int         maxWidthPx = 0;

        bool        operator==(const STextKey&) const = default;
    };

    struct STextKeyHash {
        size_t operator()(const STextKey& k) const noexcept;
    };

    // Session & layout helpers
    void         ensureProgressVar();
    bool         prepareSession(eMode mode, bool preservePrevFocus);
    void         rebuildScene(const PHLMONITOR& monitor, eMode mode);
    void         rebuildSpaces(const PHLMONITOR& monitor);
    void         recomputeWindowTargets(const PHLMONITOR& monitor);
    PHLWORKSPACE createNextWorkspace(const PHLMONITOR& monitor) const;

    // Geometry & hit-testing helpers
    static Hyprutils::Math::CBox windowVisualBoxLocal(const PHLWINDOW& w, const PHLMONITOR& monitor);
    static bool                  isDockNamespace(const std::string& ns);
    double                       shelfHeightLogical(eMode mode) const;
    double                       shelfOffsetLogical(double progress) const;
    double                       dockReserveLogical(const PHLMONITOR& monitor) const;
    bool                         isCardHighlighted(size_t idx) const;
    std::vector<size_t>          cardPaintOrder() const;
    void                         rebuildCardPaintOrder();
    Hyprutils::Math::CBox        cardCurrentBox(size_t idx, double progress) const;
    Hyprutils::Math::CBox        addSpaceBox(const PHLMONITOR& monitor, double shelfOffsetY) const;
    int                          hitTestCard(const Hyprutils::Math::Vector2D& localPos, double progress) const;
    int                          hitTestSpace(const Hyprutils::Math::Vector2D& localPos, double shelfOffsetY) const;
    bool                         hitTestAddSpace(const Hyprutils::Math::Vector2D& localPos, double shelfOffsetY) const;
    void                         refreshHoverAtCursor(double progress, double shelfOffsetY);

    // Actions
    void                     activateCard(size_t idx);
    void                     switchToSpace(size_t spaceIdx, bool closeAfter);
    void                     addNewSpace();
    void                     moveCardToSpace(size_t cardIdx, const PHLWORKSPACE& ws);
    void                     stepSelection(int delta);
    void                     updateCursorShape();
    void                     damageActiveMonitor();
    void                     damageCard(int idx);
    void                     damageSpace(int idx);
    void                     damageAddSpace();
    void                     installListeners();
    void                     clearListeners();
    void                     cleanupAfterClose();
    void                     postState(bool active, eMode mode);

    Hyprutils::Math::CRegion computeAnimDamageRegion(const PHLMONITOR& monitor, double rawP) const;
    void                     seedAnimDamage();
    void                     damageAnimationStep();

    struct SCardDrawnLayout {
        Hyprutils::Math::CBox fullBox;
        Hyprutils::Math::CBox drawnBox;
        double                scale = 1.0;
    };

    std::optional<SCardDrawnLayout> cardDrawnLayout(size_t idx, double rawP, const PHLMONITOR& mon, const PHLWINDOW& w) const;

    // Render helpers
    SP<Render::ITexture> getCachedText(const std::string& text, int fontPx, const CHyprColor& color, int maxWidthPx = 0);
    SP<Render::ITexture> findWallpaperTexture(const PHLMONITOR& monitor) const;
    void                 renderWindowCard(Render::CRenderContext& ctx, const PHLMONITOR& monitor, const Time::steady_tp& now, size_t idx, double rawP, double p);
    void  renderCardHighlight(Render::CRenderContext& ctx, const PHLWINDOW& w, const SWindowCard& card, const Hyprutils::Math::CBox& borderPx, float cardScale, float monScale,
                              double p);
    void  renderTopShelf(Render::CRenderContext& ctx, const PHLMONITOR& monitor, double p, double shelfOffsetY);
    void  renderSpaceThumb(Render::CRenderContext& ctx, const PHLMONITOR& monitor, size_t idx, const SP<Render::ITexture>& wallTex, double p, double shelfOffsetY);
    void  renderAddSpaceCard(Render::CRenderContext& ctx, const PHLMONITOR& monitor, const SP<Render::ITexture>& wallTex, double p, double shelfOffsetY);
    void  renderTopLayers(Render::CRenderContext& ctx, const PHLMONITOR& monitor, const Time::steady_tp& now);

    bool  m_active       = false;
    bool  m_scrubbing    = false;
    bool  m_postedActive = false;
    eMode m_mode         = eMode::NONE;
    std::string              m_exposeAppId;
    std::string              m_exposeAppLabel;

    PHLMONITORREF            m_monitor;
    PHLWORKSPACEREF          m_workspace;
    PHLWINDOWREF             m_prevFocus;
    PHLANIMVAR<float>        m_progress;

    std::vector<SWindowCard> m_cards;
    std::vector<size_t>      m_cardOrder;
    std::vector<SSpaceThumb> m_spaces;

    int                      m_hoveredCard  = -1;
    int                      m_selectedCard = -1;
    bool                     m_keyboardNav  = false;
    int                      m_hoveredSpace = -1;
    bool                     m_hoveredAdd   = false;

    // Drag-window-to-Space state
    bool                      m_pointerDown = false;
    bool                      m_dragging    = false;
    int                       m_dragCard    = -1;
    Hyprutils::Math::Vector2D m_dragStartPos;
    Hyprutils::Math::Vector2D m_cursorLocal;
    std::string               m_lastCursorShape;

    struct SSpaceThumbCache {
        SP<Render::IFramebuffer> fb;
        uint64_t                 sig   = 0;
        bool                     valid = false;
    };

    struct SShelfBlurCache {
        SP<Render::IFramebuffer> fb;
        PHLMONITORREF            monitor;
        uint64_t                 sig   = 0;
        bool                     valid = false;
    };

    std::unordered_map<STextKey, SP<Render::ITexture>, STextKeyHash> m_textCache;
    std::unordered_map<uint32_t, SSpaceThumbCache>                   m_spaceFBCache;
    SShelfBlurCache                                                  m_shelfBlurCache;

    PHLMONITORREF                                                    m_renderedMonitor;
    std::vector<SRedactionRect>                                      m_renderedRedactions;
    Hyprutils::Math::CRegion                                         m_prevAnimDamage;
    bool                                                             m_hasPrevAnimDamage = false;

    struct {
        CHyprSignalListener closeWindow;
        CHyprSignalListener openWindow;
        CHyprSignalListener destroyWorkspace;
        CHyprSignalListener removeMonitor;
    } m_listeners;
};

inline UP<CMissionControl> g_pMissionControl;
