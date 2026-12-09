#pragma once

#include "../../../desktop/DesktopTypes.hpp"
#include "../../../helpers/math/Math.hpp"
#include "../../../output/MonitorTypes.hpp"

#include <lua.hpp>
#include <optional>

namespace TitleBarDecor::DockTargets {
    // Lua C callback for dock_targets(table).
    int                 publishLua(lua_State* L);
    // Close targets only persistent pins; minimize/restore also use running icons.
    std::optional<CBox> find(PHLWINDOW window, bool pinnedOnly = false);
    void                forget(PHLWINDOW window);
    void                forget(PHLMONITOR monitor);
    void                clear();
}
