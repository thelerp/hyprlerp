#include "MonitorScene.hpp"

#include "../Renderer.hpp"
#include "../../event/EventBus.hpp"
#include "../../overview/MissionControl.hpp"
#include "../../output/Monitor.hpp"
#include "../../sessionLock/SessionLockManager.hpp"

using namespace Render;

CMonitorScene::CMonitorScene(PHLMONITORREF monitor) : m_monitor(monitor) {
    ;
}

void CMonitorScene::draw(CRenderContext& ctx, const Time::steady_tp& now) {
    const auto MONITOR = m_monitor.lock();
    if (!MONITOR)
        return;

    if (MONITOR->isMirror()) {
#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
        MONITOR->clearActiveOverlay(false);
#endif
        Render::renderer()->blend(false);
        Render::renderer()->renderMirrored(ctx);
        Render::renderer()->blend(true);
        Event::bus()->m_events.render.stage.emit({RENDER_POST_MIRROR, MONITOR, ctx});
        return;
    }

    const CBox GEOMETRY = {0, 0, sc<int>(MONITOR->m_transformedSize.x), sc<int>(MONITOR->m_transformedSize.y)};
#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
    if ((g_pMissionControl && g_pMissionControl->shouldRender(MONITOR)) || (SessionLock::mgr() && SessionLock::mgr()->isSessionLocked()))
        MONITOR->clearActiveOverlay(false);
#endif
    if (g_pMissionControl && g_pMissionControl->shouldRender(MONITOR))
        g_pMissionControl->render(ctx, MONITOR, now);
    else {
        if (g_pMissionControl)
            g_pMissionControl->clearRenderedFrame(MONITOR);
        Render::renderer()->renderWorkspace(ctx, MONITOR, MONITOR->m_activeWorkspace, now, GEOMETRY);
    }
    Render::renderer()->renderLockscreen(ctx, MONITOR, now, GEOMETRY);

    // Render IME above the lockscreen so it can be used to unlock the session.
    Render::renderer()->renderIME(ctx, MONITOR, now, GEOMETRY);
}
