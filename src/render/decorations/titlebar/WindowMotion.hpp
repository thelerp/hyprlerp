#pragma once

#include "../../../desktop/DesktopTypes.hpp"
#include "../../../helpers/memory/Memory.hpp"

namespace Render {
    class CRenderContext;
}

namespace TitleBarDecor {
    // Native Genie transition manager (zero function-hook trampolines; architecture-independent).
    class CWindowMotion {
      public:
        CWindowMotion();
        ~CWindowMotion();

        bool suppressed(PHLWINDOW window) const;
        bool isHiddenByMotion(const Render::CRenderContext& ctx, PHLWINDOW window) const;
    };

    inline UP<CWindowMotion> g_pWindowMotion;
}
