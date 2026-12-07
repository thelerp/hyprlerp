#pragma once

#include "../../../desktop/DesktopTypes.hpp"
#include "../../../helpers/memory/Memory.hpp"

namespace Render {
    class CRenderContext;
}

namespace LerpDecor {
    // Native Genie transition manager (zero function-hook trampolines; architecture-independent).
    class CLerpWindowMotion {
      public:
        CLerpWindowMotion();
        ~CLerpWindowMotion();

        bool suppressed(PHLWINDOW window) const;
        bool isHiddenByMotion(const Render::CRenderContext& ctx, PHLWINDOW window) const;
    };

    inline UP<CLerpWindowMotion> g_pLerpWindowMotion;
}
