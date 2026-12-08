#pragma once

#include "LerpDecorStyle.hpp"
#include "../../../desktop/DesktopTypes.hpp"
#include "../../../helpers/AnimatedVariable.hpp"
#include "../../../output/MonitorTypes.hpp"
#include "../../Framebuffer.hpp"

namespace Render {
    class CRenderContext;
}

namespace LerpDecor {
    // A bounded Genie mesh presentation of one live window.
    class CGenie {
      public:
        static UP<CGenie> capture(PHLWINDOW window, const CBox& target, float from, SP<Render::IFramebuffer> snapshot = nullptr);
        ~CGenie();

        void        toward(bool minimized);
        void        close();
        void        paint(Render::CRenderContext& ctx) const;
        bool        finished() const;
        bool        valid() const;
        bool        sameDestination(PHLWINDOW window) const;
        PHLMONITOR  monitor() const;
        void        damage();

        static void tickIdle(PHLMONITOR monitor, bool active);
        static void releaseIdle();
        static void releaseMonitor(PHLMONITOR monitor);
        static void clearPass();

      private:
        CGenie(PHLWINDOW window, const CBox& target, SP<Render::IFramebuffer> snapshot, float from);
        CBox                     currentBounds() const;

        PHLWINDOWREF             m_window;
        PHLMONITORREF            m_monitor;
        PHLWORKSPACEREF          m_workspace;
        CBox                     m_source, m_frame, m_target, m_windowBox, m_lastDamaged;
        SP<Render::IFramebuffer> m_snapshot, m_blur;
        SP<Style::Config>        m_config;
        PHLANIMVAR<float>        m_progress;
        float                    m_from    = 0.F;
        bool                     m_closing = false;
        bool                     m_private = false;
    };
}
