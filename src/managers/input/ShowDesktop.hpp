#pragma once

#include "../../desktop/DesktopTypes.hpp"
#include "../../helpers/memory/Memory.hpp"
#include "../../helpers/signal/Signal.hpp"
#include <hyprutils/math/Vector2D.hpp>
#include <vector>

class CShowDesktopController {
  public:
    bool isActive() const {
        return m_active;
    }

    bool begin();
    void setProgress(float progress);
    void finish(bool show);
    void restore(bool refocus = true);
    void toggle();

  private:
    struct SEntry {
        PHLWINDOWREF              window;
        Hyprutils::Math::Vector2D origPos;
        Hyprutils::Math::Vector2D edgePos;
    };

    void installListeners();
    void clearListeners();
    void applyPositions(bool toEdge, bool warp, float t = 1.F);
    void postState(bool active);

    bool                m_active    = false;
    bool                m_scrubbing = false;
    bool                m_restoring = false;
    PHLMONITORREF       m_monitor;
    PHLWORKSPACEREF     m_workspace;
    PHLWINDOWREF        m_prevFocus;
    std::vector<SEntry> m_entries;

    struct {
        CHyprSignalListener activeWindow;
        CHyprSignalListener openWindow;
        CHyprSignalListener activeWorkspace;
    } m_listeners;
};

inline UP<CShowDesktopController> g_pShowDesktop;
