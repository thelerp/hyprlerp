#include "Monitor.hpp"
#include "MonitorScale.hpp"
#include "../desktop/view/window/WindowEffectsController.hpp"
#include "../desktop/view/window/WindowPresentation.hpp"
#include "../helpers/MiscFunctions.hpp"
#include "../helpers/Format.hpp"
#include "../macros.hpp"
#include "SharedDefs.hpp"
#include "../helpers/TransferFunction.hpp"
#include "../helpers/math/Math.hpp"
#include "../protocols/ColorManagement.hpp"
#include "../Compositor.hpp"
#include "../config/ConfigValue.hpp"
#include "../config/shared/monitor/MonitorRuleManager.hpp"
#include "../config/shared/workspace/WorkspaceRuleManager.hpp"
#include "../config/shared/animation/AnimationTree.hpp"
#include "../protocols/GammaControl.hpp"
#include "../protocols/LayerShell.hpp"
#include "../protocols/PresentationTime.hpp"
#include "../protocols/DRMLease.hpp"
#include "../protocols/DRMSyncobj.hpp"
#include "../protocols/core/Output.hpp"
#include "../protocols/Screencopy.hpp"
#include "../protocols/ToplevelExport.hpp"
#include "../pointer/PointerManager.hpp"
#include "../pointer/PointerController.hpp"
#include "../layout/target/Target.hpp"
#include "../eventLoop/EventLoopManager.hpp"
#include "../protocols/core/Compositor.hpp"
#include "../protocols/core/Subcompositor.hpp"
#include "../protocols/core/DataDevice.hpp"
#include "../overview/MissionControl.hpp"
#include "../desktop/state/WindowState.hpp"
#include "../render/Renderer.hpp"
#include "../ipc/s2/S2.hpp"
#include "../screenshare/ScreenshareManager.hpp"
#include "../animation/AnimationManager.hpp"
#include "../animation/WorkspaceAnimationController.hpp"
#include "../input/InputManager.hpp"
#include "../fullscreen/FullscreenController.hpp"
#include "../errorOverlay/Overlay.hpp"
#include "../layout/LayoutManager.hpp"
#include "../layout/space/Space.hpp"
#include "../layout/algorithm/Algorithm.hpp"
#include "../i18n/Engine.hpp"
#include "../helpers/cm/ColorManagement.hpp"
#include "../state/MonitorState.hpp"
#include "../state/MonitorLayoutController.hpp"
#include "../state/workspace/PlacementController.hpp"
#include "../state/workspace/State.hpp"
#include "../state/workspace/LifecyclePolicyAdapter.hpp"
#include "../workspace/query/Query.hpp"
#include "../helpers/time/Time.hpp"
#include "../desktop/view/LayerSurface.hpp"
#include "../desktop/view/Popup.hpp"
#include "../desktop/state/GlobalWindowController.hpp"
#include "../desktop/state/FocusState.hpp"
#include "../desktop/state/FadingOutState.hpp"
#include "../event/EventBus.hpp"
#include "../helpers/Drm.hpp"
#include "MonitorFrameScheduler.hpp"
#include "OutputCommitCoordinator.hpp"
#include "MonitorWindowTransaction.hpp"
#include <aquamarine/output/Output.hpp>
#include "debug/log/Logger.hpp"
#include "notification/NotificationOverlay.hpp"
#include "MonitorFrameScheduler.hpp"
#include <hyprutils/memory/UniquePtr.hpp>
#include <hyprutils/string/String.hpp>
#include <hyprutils/utils/ScopeGuard.hpp>
#include <cstring>
#include <climits>
#include <cmath>
#include <optional>
#include <ranges>
#include <vector>
#include <algorithm>
#ifdef __linux__
#include <linux/sync_file.h>
#include <sys/ioctl.h>
#endif

using namespace Hyprutils::String;
using namespace Hyprutils::Utils;
using namespace Hyprutils::OS;
using enum NContentType::eContentType;
using namespace NColorManagement;
using namespace Desktop::View;
using namespace Render::GL;
using namespace Monitor;

CMonitor::CMonitor(SP<Aquamarine::IOutput> output_) : m_name(output_->name), m_state(this), m_output(output_), m_imageDescription(getDefaultImageDescription()) {
    Animation::mgr()->createAnimation(0.f, m_specialFade, Config::animationTree()->getAnimationPropertyConfig("specialWorkspaceIn"), AVARDAMAGE_NONE);
    m_specialFade->setUpdateCallback([this](auto) { Render::renderer()->damageMonitor(m_self.lock()); });
    Animation::mgr()->createAnimation(0.f, m_specialDim, Config::animationTree()->getAnimationPropertyConfig("specialWorkspaceIn"), AVARDAMAGE_NONE);
    m_specialDim->setUpdateCallback([this](auto) { Render::renderer()->damageMonitor(m_self.lock()); });
    Animation::mgr()->createAnimation(0.f, m_specialBlur, Config::animationTree()->getAnimationPropertyConfig("specialWorkspaceIn"), AVARDAMAGE_NONE);
    m_specialBlur->setUpdateCallback([this](auto) { Render::renderer()->damageMonitor(m_self.lock()); });
    static auto PZOOMFACTOR = CConfigValue<Config::FLOAT>("cursor:zoom_factor");
    Animation::mgr()->createAnimation(*PZOOMFACTOR, m_cursorZoom, Config::animationTree()->getAnimationPropertyConfig("zoomFactor"), AVARDAMAGE_NONE);
    m_cursorZoom->setUpdateCallback([this](auto) { Render::renderer()->damageMonitor(m_self.lock()); });
    Animation::mgr()->createAnimation(0.F, m_zoomAnimProgress, Config::animationTree()->getAnimationPropertyConfig("monitorAdded"), AVARDAMAGE_NONE);
    m_zoomAnimProgress->setUpdateCallback([this](auto) { Render::renderer()->damageMonitor(m_self.lock()); });
    Animation::mgr()->createAnimation(0.F, m_backgroundOpacity, Config::animationTree()->getAnimationPropertyConfig("monitorAdded"), AVARDAMAGE_NONE);
    m_backgroundOpacity->setUpdateCallback([this](auto) { Render::renderer()->damageMonitor(m_self.lock()); });
    Animation::mgr()->createAnimation(0.F, m_dpmsBlackOpacity, Config::animationTree()->getAnimationPropertyConfig("fadeDpms"), AVARDAMAGE_NONE);
    m_dpmsBlackOpacity->setUpdateCallback([this](auto) { Render::renderer()->damageMonitor(m_self.lock()); });

    m_commitCoordinator = makeUnique<COutputCommitCoordinator>(this);
}

CMonitor::~CMonitor() {
    setPipelinedScanoutSurface(nullptr);
#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
    clearActiveOverlay(false);
#endif
    clearDpmsRetry();
    clearNoDamageFrameTimer();
    m_events.destroy.emit();
    if (Render::renderer() && Render::renderer()->glBackend())
        Render::renderer()->glBackend()->destroyMonitorResources(m_self);
}

void CMonitor::onConnect(bool noRule) {
    Event::bus()->m_events.monitor.preAdded.emit(m_self.lock());
    CScopeGuard       x = {[]() { State::monitorLayoutController()->arrange(); }};

    static const bool SEAMLESS_HANDOVER = [] {
        const char* v = getenv("GREETD_SEAMLESS_HANDOVER");
        return v && std::string_view(v) == "1";
    }();
    static const auto STARTUP_TP          = Time::steadyNow();
    const bool        IS_SEAMLESS_STARTUP = SEAMLESS_HANDOVER && (Time::steadyNow() - STARTUP_TP) < std::chrono::seconds(5);
    if (IS_SEAMLESS_STARTUP) {
        m_zoomAnimProgress->setValueAndWarp(1.F);
        m_zoomAnimFrameCounter = 5;
    } else {
        m_zoomAnimProgress->setValueAndWarp(0.F);
        m_zoomAnimFrameCounter = 0;
    }

    EventLoop::mgr()->doLater([] {
        State::Workspace::placementController()->ensurePersistentWorkspacesPresent(
            nullptr, [](PHLWORKSPACE ws, PHLMONITOR mon, bool noWarp) { State::Workspace::placementController()->moveWorkspaceToMonitor(ws, mon, noWarp); });
        State::Workspace::placementController()->ensureWorkspacesOnAssignedMonitors(
            [](PHLWORKSPACE ws, PHLMONITOR mon, bool noWarp) { State::Workspace::placementController()->moveWorkspaceToMonitor(ws, mon, noWarp); });
    });

    m_listeners.frame        = m_output->events.frame.listen([this] {
        if (m_frameScheduler)
            m_frameScheduler->onFrame();
    });
    m_listeners.commit       = m_output->events.commit.listen([this] {
        if (!m_commitCoordinator->shouldForwardCommitEvent())
            return;

        m_events.commit.emit();
    });
    m_listeners.commitResult = m_output->events.commitResult.listen([this](const Aquamarine::IOutput::SCommitResult& result) { m_commitCoordinator->onCommitResult(result); });
    m_listeners.needsFrame   = m_output->events.needsFrame.listen([this] { scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_NEEDS_FRAME); });

    m_listeners.presented = m_output->events.present.listen([this](const Aquamarine::IOutput::SPresentEvent& event) {
        timespec ts{};
        auto     flags = event.flags;

        if (event.when && event.when->tv_sec > 2) {
            // drop this timestamp, it's not valid. Likely drm is cringe. We can't push it further because
            // a) it's wrong, b) our translations aren't 100% accurate and risk underflows
            ts = *event.when;
        } else {
            clock_gettime(CLOCK_MONOTONIC, &ts);
            flags &= ~Aquamarine::IOutput::AQ_OUTPUT_PRESENT_HW_CLOCK;
        }

        PROTO::presentation->onPresented(m_self.lock(), ts, event.refresh, event.seq, flags, event.commitID, event.presented);

        m_commitCoordinator->onPresented(event.commitID, event.presented);

        if (m_pendingInitialCursorUpdate) {
            m_pendingInitialCursorUpdate = false;
            EventLoop::mgr()->doLater([] {
                if (Pointer::mgr())
                    Pointer::mgr()->warpTo(Pointer::mgr()->position());
            });
        }

        if (!event.presented) {
            flushDeferredFrameCallbacks(Time::steadyNow());
            m_damage.damageEntire();
            return;
        }

        if (Render::renderer())
            Render::renderer()->notifySeamlessReady(m_id);

        if (m_pendingDpmsAnimation) {
            m_pendingDpmsAnimationCounter++;
            // we give ourselves 5 frames of a buffer. The first presentation event still doesn't usually say that we actually
            // are scanning out to the CRTC, and it could still be modesetting.
            // this is not ideal (some CRTCs will just eat frames) but it's better than nothing

            m_dpmsBlackOpacity->setValueAndWarp(1.F);

            if (m_pendingDpmsAnimationCounter == 5) {
                *m_dpmsBlackOpacity    = 0.F;
                m_pendingDpmsAnimation = false;
            }
        }

        if (m_zoomAnimFrameCounter < 5) {
            m_zoomAnimFrameCounter++;

            // we give ourselves 5 frames of a buffer. The first presentation event still doesn't usually say that we actually
            // are scanning out to the CRTC, and it could still be modesetting.
            // this is not ideal (some CRTCs will just eat frames) but it's better than nothing
            m_zoomAnimProgress->setValueAndWarp(0.F);
            if (m_zoomAnimFrameCounter == 5) {
                // start the animation for realzies
                *m_zoomAnimProgress = 1.F;
            }

            // damage the entire display to force a frame immediately
            EventLoop::mgr()->doLater([self = m_self] {
                if (!self)
                    return;

                Render::renderer()->damageMonitor(self.lock());
            });
        }

        const auto PRESENT_TP = Time::fromTimespec(&ts);
        m_lastPresentTime     = PRESENT_TP;
        m_hasPresentTime      = true;
        m_lastPresentationTimer.reset();
        clearNoDamageFrameTimer();
        if (event.refresh > 0)
            m_refreshInterval = std::chrono::nanoseconds(event.refresh);
        else if (m_refreshRate > 1.f)
            m_refreshInterval = std::chrono::nanoseconds(sc<int64_t>(1'000'000'000.0 / m_refreshRate));

        // if the monitor has no pending frames, we wont hit the no damage send frame callback path in rendermonitor
        // this becomes really noticeable in new render scheduling. causing firefox to simply wait for a new frame callback.
        // when nothing is scheduling new frames.
        auto mon = m_self.lock();
        if (!isMirror() && !Render::renderer()->shouldRenderMonitor(mon)) {
            Render::renderer()->sendFrameEventsToMonitor(mon, PRESENT_TP);
        }

        flushDeferredFrameCallbacks(PRESENT_TP);
        m_frameScheduler->onPresented(PRESENT_TP);

        m_events.presented.emit(PRESENT_TP);
    });

    m_listeners.destroy = m_output->events.destroy.listen([this] {
        LOG(Log::DEBUG, "Destroy called for monitor {}", m_name);

        m_listeners = {};

        onDisconnect(true);

        m_output              = nullptr;
        m_renderingInitPassed = false;

        State::monitorState()->remove(m_self.lock());
    });

    m_listeners.state = m_output->events.state.listen([this](const Aquamarine::IOutput::SStateEvent& event) {
        if (event.size == Vector2D{}) {
            // an indication to re-set state
            // we can't do much for createdByUser displays I think
            if (m_createdByUser)
                return;

            LOG(Log::DEBUG, "Reapplying monitor rule for {} from a state request", m_name);
            auto cpy = m_activeMonitorRule;
            applyMonitorRule(std::move(cpy));
            State::monitorLayoutController()->scheduleRecheck();
            return;
        }

        if (!m_createdByUser)
            return;

        const auto SIZE = event.size;

        m_forceSize = SIZE;

        auto rule = m_activeMonitorRule;

        if (SIZE == rule.m_resolution)
            return;

        rule.m_resolution = SIZE;

        applyMonitorRule(std::move(rule));
        State::monitorLayoutController()->scheduleRecheck();
    });

    m_frameScheduler         = makeUnique<CMonitorFrameScheduler>(m_self.lock());
    m_frameScheduler->m_self = WP<CMonitorFrameScheduler>(m_frameScheduler);
    m_windowTransaction      = makeUnique<CMonitorWindowTransaction>(m_self.lock());

    m_tearingState.canTear = m_output->getBackend() && m_output->getBackend()->type() == Aquamarine::AQ_BACKEND_DRM;

    m_description = m_output->description;
    // remove comma character from description. This allow monitor specific rules to work on monitor with comma on their description
    std::erase(m_description, ',');

    // field is backwards-compatible with intended usage of `szDescription` but excludes the parenthesized DRM node name suffix
    m_shortDescription = trim(std::format("{} {} {}", m_output->make, m_output->model, m_output->serial));
    std::erase(m_shortDescription, ',');

    if (!m_output->getBackend() || m_output->getBackend()->type() != Aquamarine::AQ_BACKEND_DRM)
        m_createdByUser = true; // should be true. WL and Headless backends should be addable / removable

    // get monitor rule that matches
    auto monitorRule = Config::monitorRuleMgr()->get(m_self.lock());

    if (m_enabled && !monitorRule.m_disabled) {
        auto cpy = monitorRule;
        applyMonitorRule(std::move(cpy));

        m_output->state->resetExplicitFences();
        m_output->state->setEnabled(true);
        m_state.commit();
        return;
    }

    // if it's disabled, disable and ignore
    if (monitorRule.m_disabled) {

        m_output->state->resetExplicitFences();
        m_output->state->setEnabled(false);

        if (!m_state.commit())
            LOG(Log::ERR, "Couldn't commit disabled state on output {}", m_name);

        m_enabled = false;

        m_listeners.frame.reset();
        return;
    }

    if (m_output->nonDesktop) {
        LOG(Log::DEBUG, "Not configuring non-desktop output");

        for (auto& [name, lease] : PROTO::lease) {
            if (!lease || m_output->getBackend() != lease->getBackend())
                continue;

            lease->offer(m_self.lock());
        }

        return;
    }

    m_enabled = true;

    // During seamless greeter handover, hold the initial KMS modeset commit until Frame 1
    // renders the handed-over wallpaper into the swapchain buffer so KMS never scans out
    // an unrendered black buffer between greeter and desktop.
    m_deferInitialCommit = IS_SEAMLESS_STARTUP && !noRule && monitorRule.m_mirrorOf.empty() && Render::renderer() && Render::renderer()->hasSeamlessWallpaper() && m_output &&
        m_output->getBackend() && m_output->getBackend()->type() == Aquamarine::eBackendType::AQ_BACKEND_DRM;

    m_output->state->resetExplicitFences();
    m_output->state->setEnabled(true);

    // set mode, also applies
    if (!noRule) {
        auto cpy = monitorRule;
        applyMonitorRule(std::move(cpy));
    }

    if (m_deferInitialCommit && (m_pixelSize.x < 1 || m_pixelSize.y < 1))
        m_deferInitialCommit = false;

    if (!m_state.commit())
        LOG(Log::WARN, "state.commit() failed in CMonitor::onCommit");

    m_damage.setSize(m_transformedSize);

    LOG(Log::DEBUG, "Added new monitor with name {} at {:j0} with size {:j0}, pointer {:x}", m_name, m_position, m_pixelSize, rc<uintptr_t>(m_output.get()));

    // Arrange monitors before handing workspaces back to this monitor. A freshly created monitor has an unset
    // position (-1, -1) until it's arranged, and moveWorkspaceToMonitor translates floating windows relative to
    // the target's position. CMonitor::moveTo deliberately doesn't shift windows when moving away from the unset
    // position, so arranging afterwards would leave returning floating windows outside of the monitor.
    State::monitorLayoutController()->arrange();

    if (!isMirror())
        State::Workspace::monitorConnected(m_self.lock());

    m_forceFullFrames = std::max(m_forceFullFrames, 3); // force at least 3 full frames to make sure there is no blinking due to double-buffering.

    if (!m_activeMonitorRule.m_mirrorOf.empty())
        setMirror(m_activeMonitorRule.m_mirrorOf);

    if (!Desktop::focusState()->monitor()) // set the last monitor if it isn't set yet
        Desktop::focusState()->rawMonitorFocus(m_self.lock());

    Render::renderer()->arrangeLayersForMonitor(m_id);
    Layout::mgr()->recalculateMonitor(m_self.lock());

    // ensure VRR (will enable if necessary)
    Config::monitorRuleMgr()->ensureVRR(m_self.lock());

    // verify last mon valid
    bool found = false;
    for (auto const& m : State::monitorState()->monitors()) {
        if (m == Desktop::focusState()->monitor()) {
            found = true;
            break;
        }
    }

    if (!found)
        Desktop::focusState()->rawMonitorFocus(m_self.lock());

    scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_NEW_MONITOR);

    PROTO::gamma->applyGammaToState(m_self.lock());

    m_events.connect.emit();

    IPC::Socket2::sock()->postEvent({"monitoradded", m_name});
    IPC::Socket2::sock()->postEvent({"monitoraddedv2", std::format("{},{},{}", m_id, m_name, m_shortDescription)});
    Event::bus()->m_events.monitor.added.emit(m_self.lock());
}

void CMonitor::onDisconnect(bool destroy) {
    Event::bus()->m_events.monitor.preRemoved.emit(m_self.lock());
    CScopeGuard x = {[this]() {
        if (Core::compositor()->m_isShuttingDown)
            return;
        IPC::Socket2::sock()->postEvent({"monitorremoved", m_name});
        IPC::Socket2::sock()->postEvent({"monitorremovedv2", std::format("{},{},{}", m_id, m_name, m_shortDescription)});
        Event::bus()->m_events.monitor.removed.emit(m_self.lock());
        State::monitorLayoutController()->scheduleRecheck();
    }};

    m_frameScheduler.reset();
    flushDeferredFrameCallbacks(Time::steadyNow());
    m_windowTransaction.reset();
    m_commitCoordinator->cancelPending();
    m_deferInitialCommit         = false;
    m_pendingInitialCursorUpdate = false;
    clearModeRetry();
    clearDpmsRetry();
    clearNoDamageFrameTimer();
    setPipelinedScanoutSurface(nullptr);
    resetScanoutFeedback();
#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
    clearActiveOverlay(false);
#endif

    if (!m_enabled || Core::compositor()->m_isShuttingDown)
        return;

    LOG(Log::DEBUG, "onDisconnect called for {}", m_name);

    m_events.disconnect.emit();
    if (Render::renderer() && Render::renderer()->glBackend())
        Render::renderer()->glBackend()->destroyMonitorResources(m_self);

    // Cleanup everything. Move windows back, snap cursor, shit.
    PHLMONITOR BACKUPMON = nullptr;
    for (auto const& m : State::monitorState()->monitors()) {
        if (m.get() != this) {
            BACKUPMON = m;
            break;
        }
    }

    // remove mirror
    if (m_mirrorOf) {
        std::erase(m_mirrorOf->m_mirrors, m_self);

        // unlock software for mirrored monitor
        Pointer::mgr()->unlockSoftwareForMonitor(m_mirrorOf.lock());
        m_mirrorOf.reset();
    }

    if (!m_mirrors.empty()) {
        for (auto const& m : m_mirrors) {
            m->setMirror("");
        }

        Config::monitorRuleMgr()->scheduleReload();
    }

    m_listeners.frame.reset();
    m_listeners.presented.reset();
    m_listeners.needsFrame.reset();
    m_listeners.commit.reset();
    m_listeners.commitResult.reset();

    for (size_t i = 0; i < 4; ++i) {
        for (auto const& ls : m_layerSurfaceLayers[i]) {
            if (ls->m_layerSurface)
                ls->m_layerSurface->sendClosed();
        }
        m_layerSurfaceLayers[i].clear();
    }

    LOG(Log::DEBUG, "Removed monitor {}!", m_name);

    m_enabled             = false;
    m_renderingInitPassed = false;

    State::Workspace::monitorDisconnected(m_self.lock());

    if (BACKUPMON) {
        // snap cursor
        Pointer::pointerController()->warpTo(BACKUPMON->m_position + BACKUPMON->m_transformedSize / 2.F, true);
    } else {
        Desktop::focusState()->resetWindowFocus();
        Desktop::focusState()->rawMonitorFocus(nullptr);
    }

    if (m_activeWorkspace)
        m_activeWorkspace->setVisible(false);
    m_activeWorkspace.reset();

    if (m_output) {
        m_output->state->resetExplicitFences();
        m_output->state->setAdaptiveSync(false);
        m_output->state->setEnabled(false);

        if (!m_state.commit())
            LOG(Log::WARN, "state.commit() failed in CMonitor::onDisconnect");
    }

    if (Desktop::focusState()->monitor() == m_self)
        Desktop::focusState()->rawMonitorFocus(BACKUPMON);

    if (Render::renderer()->m_mostHzMonitor == m_self) {
        int        mostHz         = 0;
        PHLMONITOR pMonitorMostHz = nullptr;

        for (auto const& m : State::monitorState()->monitors()) {
            if (m->m_refreshRate > mostHz && m != m_self) {
                pMonitorMostHz = m;
                mostHz         = m->m_refreshRate;
            }
        }

        Render::renderer()->m_mostHzMonitor = pMonitorMostHz;
    }
}

static NColorManagement::eTransferFunction chooseTF(NTransferFunction::eTF tf) {
    const auto sdrEOTF = NTransferFunction::fromConfig();

    switch (tf) {
        case NTransferFunction::TF_GAMMA22:
        case NTransferFunction::TF_FORCED_GAMMA22: return NColorManagement::CM_TRANSFER_FUNCTION_GAMMA22;
        case NTransferFunction::TF_DEFAULT:
        case NTransferFunction::TF_SRGB: return NColorManagement::CM_TRANSFER_FUNCTION_SRGB;

        case NTransferFunction::TF_AUTO: // use global setting
            switch (sdrEOTF) {
                case NTransferFunction::TF_AUTO: return NColorManagement::CM_TRANSFER_FUNCTION_GAMMA22;
                default: return chooseTF(sdrEOTF);
            }

        default: UNREACHABLE();
    }
}

void CMonitor::applyCMType(NCMType::eCMType cmType, NTransferFunction::eTF cmSdrEotf) {
    // SDR presets must not carry EDID HDR metadata, or clients see headroom an SDR transfer function can't encode
    const bool                                                        hdrPreset           = cmType == NCMType::CM_HDR || cmType == NCMType::CM_HDR_EDID;
    auto                                                              oldImageDescription = m_imageDescription;
    const auto                                                        chosenSdrEotf       = chooseTF(cmSdrEotf);

    const auto                                                        masteringPrimaries  = getMasteringPrimaries();
    const NColorManagement::SImageDescription::SPCMasteringLuminances masteringLuminances = hdrPreset ? getMasteringLuminances() : SImageDescription::SPCMasteringLuminances{};

    const auto                                                        maxFALL = hdrPreset ? this->maxFALL() : 0;
    const auto                                                        maxCLL  = hdrPreset ? this->maxCLL() : 0;

    switch (cmType) {
        case NCMType::CM_SRGB:
            m_imageDescription = CImageDescription::from({.transferFunction = chosenSdrEotf,
                                                          .primariesNameSet = true,
                                                          .primariesNamed   = NColorManagement::CM_PRIMARIES_SRGB,
                                                          .primaries        = NColorManagement::getPrimaries(NColorManagement::CM_PRIMARIES_SRGB)});
            break; // assumes SImageDescription defaults to sRGB
        case NCMType::CM_WIDE:
            m_imageDescription = CImageDescription::from({.transferFunction    = chosenSdrEotf,
                                                          .primariesNameSet    = true,
                                                          .primariesNamed      = NColorManagement::CM_PRIMARIES_BT2020,
                                                          .primaries           = NColorManagement::getPrimaries(NColorManagement::CM_PRIMARIES_BT2020),
                                                          .masteringPrimaries  = masteringPrimaries,
                                                          .masteringLuminances = masteringLuminances,
                                                          .maxCLL              = maxCLL,
                                                          .maxFALL             = maxFALL});
            break;
        case NCMType::CM_DCIP3:
            m_imageDescription = CImageDescription::from({.transferFunction    = chosenSdrEotf,
                                                          .primariesNameSet    = true,
                                                          .primariesNamed      = NColorManagement::CM_PRIMARIES_DCI_P3,
                                                          .primaries           = NColorManagement::getPrimaries(NColorManagement::CM_PRIMARIES_DCI_P3),
                                                          .masteringPrimaries  = masteringPrimaries,
                                                          .masteringLuminances = masteringLuminances,
                                                          .maxCLL              = maxCLL,
                                                          .maxFALL             = maxFALL});
            break;
        case NCMType::CM_DP3:
            m_imageDescription = CImageDescription::from({.transferFunction    = chosenSdrEotf,
                                                          .primariesNameSet    = true,
                                                          .primariesNamed      = NColorManagement::CM_PRIMARIES_DISPLAY_P3,
                                                          .primaries           = NColorManagement::getPrimaries(NColorManagement::CM_PRIMARIES_DISPLAY_P3),
                                                          .masteringPrimaries  = masteringPrimaries,
                                                          .masteringLuminances = masteringLuminances,
                                                          .maxCLL              = maxCLL,
                                                          .maxFALL             = maxFALL});
            break;
        case NCMType::CM_ADOBE:
            m_imageDescription = CImageDescription::from({.transferFunction    = chosenSdrEotf,
                                                          .primariesNameSet    = true,
                                                          .primariesNamed      = NColorManagement::CM_PRIMARIES_ADOBE_RGB,
                                                          .primaries           = NColorManagement::getPrimaries(NColorManagement::CM_PRIMARIES_ADOBE_RGB),
                                                          .masteringPrimaries  = masteringPrimaries,
                                                          .masteringLuminances = masteringLuminances,
                                                          .maxCLL              = maxCLL,
                                                          .maxFALL             = maxFALL});
            break;
        case NCMType::CM_EDID:
            m_imageDescription = CImageDescription::from({.transferFunction    = chosenSdrEotf,
                                                          .primariesNameSet    = false,
                                                          .primariesNamed      = NColorManagement::CM_PRIMARIES_BT2020,
                                                          .primaries           = masteringPrimaries,
                                                          .masteringPrimaries  = masteringPrimaries,
                                                          .masteringLuminances = masteringLuminances,
                                                          .maxCLL              = maxCLL,
                                                          .maxFALL             = maxFALL});
            break;
        case NCMType::CM_HDR:
        case NCMType::CM_HDR_EDID: m_imageDescription = getHDRImageDescription(cmType); break;
        default: UNREACHABLE();
    }

    if (oldImageDescription != m_imageDescription)
        onImageDescriptionChanged();
}

void CMonitor::onImageDescriptionChanged() {
    if (PROTO::colorManagement)
        PROTO::colorManagement->onMonitorImageDescriptionChanged(m_self);
    m_blurFBDirty = true;
    // the output's colour transform changed, so everything already composited is stale
    if (Render::renderer())
        Render::renderer()->damageMonitor(m_self.lock());
    m_events.imageDescriptionChanged.emit();
}

bool CMonitor::applyMonitorRuleSoft(Config::CMonitorRule&& pMonitorRule) {
    m_activeMonitorRule = std::move(pMonitorRule);
    m_reservedArea.setStatic(m_activeMonitorRule.m_reservedArea);
    m_transform         = m_activeMonitorRule.m_transform;
    m_supportsWideColor = m_activeMonitorRule.m_supportsWideColor;
    m_supportsHDR       = m_activeMonitorRule.m_supportsHDR;

    if (m_activeMonitorRule.m_iccFile.empty()) {
        // only apply explicit cm settings if we have no icc file

        m_cmType = m_activeMonitorRule.m_cmType;
        switch (m_cmType) {
            case NCMType::CM_AUTO: m_cmType = m_enabled10bit && supportsWideColor() ? NCMType::CM_WIDE : NCMType::CM_SRGB; break;
            case NCMType::CM_EDID: m_cmType = m_output->parsedEDID.chromaticityCoords.has_value() ? NCMType::CM_EDID : NCMType::CM_SRGB; break;
            case NCMType::CM_HDR:
            case NCMType::CM_HDR_EDID: m_cmType = supportsHDR() ? m_cmType : NCMType::CM_SRGB; break;
            default: break;
        }

        m_sdrEotf = m_activeMonitorRule.m_sdrEotf;

        m_sdrMinLuminance = m_activeMonitorRule.m_sdrMinLuminance;
        m_sdrMaxLuminance = m_activeMonitorRule.m_sdrMaxLuminance;

        m_minLuminance    = m_activeMonitorRule.m_minLuminance;
        m_maxLuminance    = m_activeMonitorRule.m_maxLuminance;
        m_maxAvgLuminance = m_activeMonitorRule.m_maxAvgLuminance;

        applyCMType(m_cmType, m_sdrEotf);

        m_sdrSaturation = m_activeMonitorRule.m_sdrSaturation;
        m_sdrBrightness = m_activeMonitorRule.m_sdrBrightness;
    } else {
        auto image = NColorManagement::SImageDescription::fromICC(m_activeMonitorRule.m_iccFile);
        if (!image) {
            LOG(Log::ERR, "icc for {} ({}) failed: {}", m_name, m_activeMonitorRule.m_iccFile, image.error());
            ErrorOverlay::overlay()->queueError(std::format("failed to apply icc {} to {}: {}", m_activeMonitorRule.m_iccFile, m_name, image.error()));
        } else {
            m_imageDescription = CImageDescription::from(*image);
            if (!m_imageDescription) {
                LOG(Log::ERR, "icc for {} ({}) failed 2: {}", m_name, m_activeMonitorRule.m_iccFile, image.error());
                ErrorOverlay::overlay()->queueError(std::format("failed to apply icc {} to {}: {}", m_activeMonitorRule.m_iccFile, m_name, image.error()));
                m_imageDescription = CImageDescription::from(SImageDescription{});
            }

            // an ICC overrides the preset
            m_cmType = NCMType::CM_SRGB;
            onImageDescriptionChanged();
        }
    }

    updateVCGTRamps();

    Vector2D xfmd     = m_transform % 2 == 1 ? Vector2D{m_pixelSize.y, m_pixelSize.x} : m_pixelSize;
    m_size            = (xfmd / m_scale).round();
    m_transformedSize = xfmd;

    if (m_createdByUser) {
        CBox transformedBox = {0, 0, m_transformedSize.x, m_transformedSize.y};
        transformedBox.transform(Math::wlTransformToHyprutils(Math::invertTransform(m_transform)), m_transformedSize.x, m_transformedSize.y);

        m_pixelSize = Vector2D(transformedBox.width, transformedBox.height);
    }

    updateMatrix();

    m_damage.setSize(m_transformedSize);

    setMirror(m_activeMonitorRule.m_mirrorOf);

    m_events.modeChanged.emit();
    markDirty(MONITOR_DIRTY_WORKAREA);

    return true;
}

bool CMonitor::applyMonitorRule(Config::CMonitorRule&& pMonitorRule) {

    static auto PDISABLESCALECHECKS = CConfigValue<Config::BOOL>("debug:disable_scale_checks");

    LOG(Log::DEBUG, "Applying monitor rule for {}", m_name);

    if (m_forceSize.has_value())
        m_activeMonitorRule.m_resolution = m_forceSize.value();

    const auto RULE = &pMonitorRule;

    // if it's disabled, disable and ignore
    if (RULE->m_disabled) {
        m_output->state->resetExplicitFences();
        m_output->state->setAdaptiveSync(false);
        m_output->state->setEnabled(false);

        if (!m_state.commit()) {
            LOG(Log::WARN, "state.commit() failed in CMonitor::applyMonitorRule");
            return false;
        }

        m_activeMonitorRule = std::move(pMonitorRule);

        m_events.modeChanged.emit();

        return true;
    }

    // don't touch VR headsets
    if (m_output->nonDesktop)
        return true;

    const bool autoScale = RULE->m_scale <= 0.1;

    m_transform = RULE->m_transform;

    // accumulate requested modes in reverse order (cause inesrting at front is inefficient)
    std::vector<SP<Aquamarine::SOutputMode>> requestedModes;
    std::string                              requestedStr = "unknown";

    // use sortFunc, add best 3 to requestedModes in reverse, since we test in reverse
    auto addBest3Modes = [&](auto const& sortFunc) {
        auto sortedModes = m_output->modes;
        std::ranges::sort(sortedModes, sortFunc);
        if (sortedModes.size() > 3)
            sortedModes.erase(sortedModes.begin() + 3, sortedModes.end());
        requestedModes.insert_range(requestedModes.end(), sortedModes | std::views::reverse);
    };

    // last fallback is always preferred mode
    if (!m_output->preferredMode())
        LOG(Log::ERR, "Monitor {} has NO PREFERRED MODE", m_name);
    else
        requestedModes.push_back(m_output->preferredMode());

    if (RULE->m_resolution == Vector2D()) {
        requestedStr = "preferred";

        // fallback to first 3 modes if preferred fails/doesn't exist
        requestedModes = m_output->modes;
        if (requestedModes.size() > 3)
            requestedModes.erase(requestedModes.begin() + 3, requestedModes.end());
        std::ranges::reverse(requestedModes.begin(), requestedModes.end());

        if (m_output->preferredMode())
            requestedModes.push_back(m_output->preferredMode());
    } else if (RULE->m_resolution == Vector2D(-1, -1)) {
        requestedStr = "highrr";

        // sort prioritizing refresh rate 1st and resolution 2nd, then add best 3
        addBest3Modes([](auto const& a, auto const& b) {
            if (std::round(a->refreshRate) > std::round(b->refreshRate))
                return true;
            else if (DELTALESSTHAN(sc<float>(a->refreshRate), sc<float>(b->refreshRate), 1.F) && a->pixelSize.x > b->pixelSize.x && a->pixelSize.y > b->pixelSize.y)
                return true;
            return false;
        });
    } else if (RULE->m_resolution == Vector2D(-1, -2)) {
        requestedStr = "highres";

        // sort prioritizing resolution 1st and refresh rate 2nd, then add best 3
        addBest3Modes([](auto const& a, auto const& b) {
            if (a->pixelSize.x > b->pixelSize.x && a->pixelSize.y > b->pixelSize.y)
                return true;
            else if (DELTALESSTHAN(a->pixelSize.x, b->pixelSize.x, 1) && DELTALESSTHAN(a->pixelSize.y, b->pixelSize.y, 1) &&
                     std::round(a->refreshRate) > std::round(b->refreshRate))
                return true;
            return false;
        });
    } else if (RULE->m_resolution == Vector2D(-1, -3)) {
        requestedStr = "maxwidth";

        // sort prioritizing widest resolution 1st and refresh rate 2nd, then add best 3
        addBest3Modes([](auto const& a, auto const& b) {
            if (a->pixelSize.x > b->pixelSize.x)
                return true;
            if (a->pixelSize.x == b->pixelSize.x && std::round(a->refreshRate) > std::round(b->refreshRate))
                return true;
            return false;
        });
    } else if (RULE->m_resolution != Vector2D()) {
        // user requested mode
        requestedStr = std::format("{:X0}@{:.2f}Hz", RULE->m_resolution, RULE->m_refreshRate);

        // sort by closeness to requested, then add best 3
        addBest3Modes([&](auto const& a, auto const& b) {
            if (abs(a->pixelSize.x - RULE->m_resolution.x) < abs(b->pixelSize.x - RULE->m_resolution.x))
                return true;
            if (a->pixelSize.x == b->pixelSize.x && abs(a->pixelSize.y - RULE->m_resolution.y) < abs(b->pixelSize.y - RULE->m_resolution.y))
                return true;
            if (a->pixelSize == b->pixelSize && abs((a->refreshRate / 1000.f) - RULE->m_refreshRate) < abs((b->refreshRate / 1000.f) - RULE->m_refreshRate))
                return true;
            return false;
        });

        // if the best mode isn't close to requested, then try requested as custom mode first
        if (!requestedModes.empty()) {
            auto bestMode = requestedModes.back();
            if (!DELTALESSTHAN(bestMode->pixelSize.x, RULE->m_resolution.x, 1) || !DELTALESSTHAN(bestMode->pixelSize.y, RULE->m_resolution.y, 1) ||
                !DELTALESSTHAN(bestMode->refreshRate / 1000.f, RULE->m_refreshRate, 1))
                requestedModes.push_back(
                    makeShared<Aquamarine::SOutputMode>(Aquamarine::SOutputMode{.pixelSize = RULE->m_resolution, .refreshRate = RULE->m_refreshRate * 1000.f}));
        }

        // then if requested is custom, try custom mode first
        if (RULE->m_drmMode.type == DRM_MODE_TYPE_USERDEF) {
            if (!m_output->getBackend() || m_output->getBackend()->type() != Aquamarine::eBackendType::AQ_BACKEND_DRM)
                LOG(Log::ERR, "Tried to set custom modeline on non-DRM output");
            else
                requestedModes.push_back(makeShared<Aquamarine::SOutputMode>(Aquamarine::SOutputMode{
                    .pixelSize = {RULE->m_drmMode.hdisplay, RULE->m_drmMode.vdisplay}, .refreshRate = RULE->m_drmMode.vrefresh, .modeInfo = RULE->m_drmMode}));
        }
    }

    const auto WAS10B             = m_enabled10bit;
    const auto OLDPIXELSIZE       = m_pixelSize;
    const auto OLDTRANSFORMEDSIZE = m_transformedSize;
    bool       success            = false;

    // Needed in case we are switching from a custom modeline to a standard mode
    m_customDrmMode = {};
    m_currentMode   = nullptr;

    const auto initialFormat = m_drmFormat != DRM_FORMAT_INVALID ? m_drmFormat : DRM_FORMAT_XRGB8888;
    m_output->state->setFormat(initialFormat);
    m_prevDrmFormat = m_drmFormat;
    m_drmFormat     = initialFormat;
    m_output->state->resetExplicitFences();

    if (Env::isTrace()) {
        LOG(Log::TRACE, "Monitor {} requested modes:", m_name);
        if (requestedModes.empty())
            LOG(Log::TRACE, "| None");
        else {
            for (auto const& mode : requestedModes | std::views::reverse) {
                LOG(Log::TRACE, "| {:X0}@{:.2f}Hz", mode->pixelSize, mode->refreshRate / 1000.f);
            }
        }
    }

    for (auto const& mode : requestedModes | std::views::reverse) {
        std::string modeStr = std::format("{:X0}@{:.2f}Hz", mode->pixelSize, mode->refreshRate / 1000.f);

        if (mode->modeInfo.has_value() && mode->modeInfo->type == DRM_MODE_TYPE_USERDEF) {
            m_state.applyCustomModeWithSwapchain(mode);

            if (!m_state.test()) {
                LOG(Log::ERR, "Monitor {}: REJECTED custom mode {}!", m_name, modeStr);
                continue;
            }

            m_customDrmMode = mode->modeInfo.value();
        } else {
            m_state.applyModeWithSwapchain(mode);

            if (!m_state.test()) {
                LOG(Log::ERR, "Monitor {}: REJECTED available mode {}!", m_name, modeStr);
                if (mode->preferred)
                    LOG(Log::ERR, "Monitor {}: REJECTED preferred mode!!!", m_name);
                continue;
            }

            m_customDrmMode = {};
        }

        m_refreshRate = mode->refreshRate / 1000.f;
        m_size        = mode->pixelSize;
        m_currentMode = mode;

        success = true;

        if (mode->preferred)
            LOG(Log::DEBUG, "Monitor {}: requested {}, using preferred mode {}", m_name, requestedStr, modeStr);
        else if (mode->modeInfo.has_value() && mode->modeInfo->type == DRM_MODE_TYPE_USERDEF)
            LOG(Log::DEBUG, "Monitor {}: requested {}, using custom mode {}", m_name, requestedStr, modeStr);
        else
            LOG(Log::DEBUG, "Monitor {}: requested {}, using available mode {}", m_name, requestedStr, modeStr);

        break;
    }

    // try requested as custom mode jic it works
    if (!success && RULE->m_resolution.x > 0 && RULE->m_resolution.y > 0) {
        auto        refreshRate = (m_output->getBackend() && m_output->getBackend()->type() == Aquamarine::eBackendType::AQ_BACKEND_DRM) ? RULE->m_refreshRate * 1000 : 0;
        auto        mode        = makeShared<Aquamarine::SOutputMode>(Aquamarine::SOutputMode{.pixelSize = RULE->m_resolution, .refreshRate = refreshRate});
        std::string modeStr     = std::format("{:X0}@{:.2f}Hz", mode->pixelSize, mode->refreshRate / 1000.f);

        m_state.applyCustomModeWithSwapchain(mode);

        if (m_state.test()) {
            LOG(Log::DEBUG, "Monitor {}: requested {}, using custom mode {}", m_name, requestedStr, modeStr);

            m_refreshRate   = mode->refreshRate / 1000.f;
            m_size          = mode->pixelSize;
            m_currentMode   = mode;
            m_customDrmMode = {};

            success = true;
        } else
            LOG(Log::ERR, "Monitor {}: REJECTED custom mode {}!", m_name, modeStr);
    }

    // try any of the modes if none of the above work
    if (!success) {
        for (auto const& mode : m_output->modes) {
            m_state.applyModeWithSwapchain(mode);

            if (!m_state.test())
                continue;

            auto errorMessage = I18n::i18nEngine()->localize(I18n::TXT_KEY_NOTIF_MONITOR_MODE_FAIL,
                                                             {{"name", m_name}, {"mode", std::format("{:X0}@{:.2f}Hz", mode->pixelSize, mode->refreshRate / 1000.f)}});
            LOG(Log::WARN, errorMessage);
            Notification::overlay()->addNotification(errorMessage, CHyprColor(0xff0000ff), 5000, ICON_WARNING);

            m_refreshRate   = mode->refreshRate / 1000.f;
            m_size          = mode->pixelSize;
            m_currentMode   = mode;
            m_customDrmMode = {};

            success = true;

            break;
        }
    }

    if (!success) {
        m_activeMonitorRule = std::move(pMonitorRule);
        LOG(Log::ERR, "Monitor {} has NO FALLBACK MODES, and an INVALID one was requested: {:X0}@{:.2f}Hz", m_name, RULE->m_resolution, RULE->m_refreshRate);
        scheduleModeRetry();
        return false;
    }

    clearModeRetry();

    const auto OLD_PIXEL_SIZE = m_pixelSize;

    m_vrrActive = m_output->state->state().adaptiveSync // disabled here, will be tested in CConfigManager::ensureVRR()
        || m_createdByUser;                             // wayland backend doesn't allow for disabling adaptive_sync

    m_pixelSize = m_size;

    m_output->state->setMaxBpc(RULE->m_enable10bit ? 10 : 8);

    static constexpr auto formats10bit = std::to_array<uint32_t>({DRM_FORMAT_XRGB2101010, DRM_FORMAT_XBGR2101010});
    static constexpr auto formats8bit  = std::to_array<uint32_t>({DRM_FORMAT_XRGB8888, DRM_FORMAT_XBGR8888});

    const bool            set10bit = RULE->m_enable10bit && trySetFormat(formats10bit);
    if (!set10bit)
        trySetFormat(formats8bit);

    m_enabled10bit = set10bit;

    if (autoScale)
        m_scale = getDefaultScale();
    else
        m_scale = RULE->m_scale;

    m_setScale = m_scale;

    if (!*PDISABLESCALECHECKS) {
        if (const auto scale = cleanScale(m_pixelSize, m_scale))
            m_scale = *scale;
        else {
            // Invalid scale, find the nearest one that produces integral logical pixels.
            float searchScale = std::round(m_scale * SCALE_DENOMINATOR);
            bool  found       = false;
            for (size_t i = 1; i < 90; ++i) {
                double   scaleUp   = (searchScale + i) / SCALE_DENOMINATOR;
                double   scaleDown = (searchScale - i) / SCALE_DENOMINATOR;

                Vector2D logicalUp   = m_pixelSize / scaleUp;
                Vector2D logicalDown = m_pixelSize / scaleDown;

                if (logicalUp == logicalUp.round()) {
                    found       = true;
                    searchScale = scaleUp;
                    break;
                }
                if (logicalDown == logicalDown.round()) {
                    found       = true;
                    searchScale = scaleDown;
                    break;
                }
            }

            if (!found) {
                if (autoScale)
                    m_scale = std::round(searchScale / SCALE_DENOMINATOR);
                else {
                    LOG(Log::ERR, "Invalid scale passed to monitor, {} failed to find a clean divisor", m_scale);
                    ErrorOverlay::overlay()->queueError(std::format("Invalid scale passed to monitor {}, failed to find a clean divisor", m_name));
                    m_scale = getDefaultScale();
                }
            } else {
                if (!autoScale) {
                    LOG(Log::ERR, "Invalid scale passed to monitor, {} found suggestion {}", m_scale, searchScale);
                    static auto PDISABLENOTIFICATION = CConfigValue<Config::BOOL>("misc:disable_scale_notification");
                    if (!*PDISABLENOTIFICATION) {
                        Notification::overlay()->addNotification(
                            I18n::i18nEngine()->localize(I18n::TXT_KEY_NOTIF_MONITOR_AUTO_SCALE,
                                                         {{"name", m_name}, {"scale", std::format("{:.2f}", m_scale)}, {"fixed_scale", std::format("{:.2f}", searchScale)}}),
                            CHyprColor(1.0, 0.0, 0.0, 1.0), 5000, ICON_WARNING);
                    }
                }
                m_scale = searchScale;
            }
        }
    }

    m_output->scheduleFrame();

    if (!m_state.commit()) {
        LOG(Log::ERR, "Couldn't commit output named {}", m_name);
        return false;
    }

    Vector2D xfmd     = m_transform % 2 == 1 ? Vector2D{m_pixelSize.y, m_pixelSize.x} : m_pixelSize;
    m_size            = (xfmd / m_scale).round();
    m_transformedSize = xfmd;

    if (WAS10B != m_enabled10bit || OLDPIXELSIZE != m_pixelSize || OLDTRANSFORMEDSIZE != m_transformedSize) {
        m_resources.reset(); // TODO skip for 10bit change and fp16?

        if (Render::renderer() && Render::renderer()->glBackend())
            Render::renderer()->glBackend()->destroyMonitorResources(m_self);
    }

    applyMonitorRuleSoft(std::move(pMonitorRule));

    if (OLD_PIXEL_SIZE != m_pixelSize || OLDTRANSFORMEDSIZE != m_transformedSize) {
        m_background.reset();
        m_splash.reset();
    }

    LOG(Log::DEBUG, "Monitor {} data dump: res {:X}@{:.2f}Hz, scale {:.2f}, transform {}, pos {:X}, 10b {}", m_name, m_pixelSize, m_refreshRate, m_scale, sc<int>(m_transform),
        m_position, sc<int>(m_enabled10bit));

    m_events.modeChanged.emit();
    markDirty(MONITOR_DIRTY_WORKAREA);

    return true;
}

bool CMonitor::testMonitorRule(const Config::CMonitorRule& rule) {
    if (m_isUnsafeFallback)
        return true;

    if (!m_output || !m_output->state)
        return false;

    if (rule.m_disabled || m_output->nonDesktop)
        return true;

    const auto                 savedOutputState = m_output->state->saveState();
    const bool                 hasSwapchain     = m_output->swapchain != nullptr;
    SP<Aquamarine::CSwapchain> scratchSwapchain;

    CScopeGuard                restoreGuard([&]() { m_output->state->restoreState(savedOutputState); });

    const auto                 is10BitFormat = [](uint32_t fmt) {
        return fmt == DRM_FORMAT_XRGB2101010 || fmt == DRM_FORMAT_XBGR2101010 || fmt == DRM_FORMAT_ARGB2101010 || fmt == DRM_FORMAT_ABGR2101010;
    };

    const uint32_t currentFormat =
        m_drmFormat != DRM_FORMAT_INVALID ? m_drmFormat : (savedOutputState.state.drmFormat != DRM_FORMAT_INVALID ? savedOutputState.state.drmFormat : DRM_FORMAT_XRGB8888);
    uint32_t probeFormat = currentFormat;

    if (rule.m_enable10bit != is10BitFormat(currentFormat)) {
        const auto renderFormats = m_output->getRenderFormats();
        const auto pickFormat    = [&](std::span<const uint32_t> preferred) -> std::optional<uint32_t> {
            for (const uint32_t fmt : preferred) {
                if (std::ranges::any_of(renderFormats, [fmt](const auto& rf) { return rf.drmFormat == fmt; }))
                    return fmt;
            }
            return std::nullopt;
        };

        if (rule.m_enable10bit) {
            static constexpr auto formats10bit = std::to_array<uint32_t>({DRM_FORMAT_XRGB2101010, DRM_FORMAT_ARGB2101010, DRM_FORMAT_XBGR2101010, DRM_FORMAT_ABGR2101010});
            if (const auto picked = pickFormat(formats10bit))
                probeFormat = *picked;
        } else {
            static constexpr auto formats8bit = std::to_array<uint32_t>({DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888, DRM_FORMAT_XBGR8888, DRM_FORMAT_ABGR8888});
            if (const auto picked = pickFormat(formats8bit))
                probeFormat = *picked;
            else
                probeFormat = DRM_FORMAT_XRGB8888;
        }
    }

    const auto runTest = [&](const SP<Aquamarine::SOutputMode>& mode, bool isCustom) -> bool {
        if (isCustom)
            m_output->state->setCustomMode(mode);
        else
            m_output->state->setMode(mode);

        if (hasSwapchain && mode) {
            const auto& liveOpts = m_output->swapchain->currentOptions();
            if (liveOpts.length > 0 && liveOpts.scanout && liveOpts.size == mode->pixelSize && liveOpts.format == probeFormat) {
                auto buf = m_output->swapchain->next(nullptr);
                m_output->swapchain->rollback();
                if (!buf)
                    return false;
                m_output->state->setBuffer(std::move(buf));
            } else {
                auto allocator = m_output->swapchain->getAllocator();
                if (!allocator)
                    return false;

                if (!scratchSwapchain)
                    scratchSwapchain = Aquamarine::CSwapchain::create(allocator, m_output->getBackend());

                auto scratchOpts    = liveOpts;
                scratchOpts.length  = 1;
                scratchOpts.size    = mode->pixelSize;
                scratchOpts.format  = probeFormat;
                scratchOpts.scanout = true;

                if (!scratchSwapchain->reconfigure(scratchOpts))
                    return false;

                auto buf = scratchSwapchain->next(nullptr);
                if (!buf)
                    return false;
                m_output->state->setBuffer(std::move(buf));
            }
        }

        return m_output->test();
    };

    m_output->state->setEnabled(true);
    if (rule.m_vrr.has_value())
        m_output->state->setAdaptiveSync(rule.m_vrr.value_or(0) == 1);
    m_output->state->setFormat(probeFormat);
    m_output->state->setMaxBpc(rule.m_enable10bit ? 10 : 8);

    std::vector<SP<Aquamarine::SOutputMode>> requestedModes;

    auto                                     addBest3Modes = [&](auto const& sortFunc) {
        auto sortedModes = m_output->modes;
        std::ranges::sort(sortedModes, sortFunc);
        if (sortedModes.size() > 3)
            sortedModes.erase(sortedModes.begin() + 3, sortedModes.end());
        requestedModes.insert_range(requestedModes.end(), sortedModes | std::views::reverse);
    };

    const bool isExplicitRes = rule.m_resolution.x > 0 && rule.m_resolution.y > 0;

    if (rule.m_drmMode.type == DRM_MODE_TYPE_USERDEF) {
        if (!m_output->getBackend() || m_output->getBackend()->type() != Aquamarine::eBackendType::AQ_BACKEND_DRM)
            return false;

        auto customMode = makeShared<Aquamarine::SOutputMode>(Aquamarine::SOutputMode{
            .pixelSize = {rule.m_drmMode.hdisplay, rule.m_drmMode.vdisplay}, .refreshRate = rule.m_drmMode.vrefresh, .modeInfo = rule.m_drmMode});
        return runTest(customMode, true);
    }

    if (isExplicitRes) {
        std::vector<SP<Aquamarine::SOutputMode>> matchingModes;
        for (const auto& mode : m_output->modes) {
            if (DELTALESSTHAN(mode->pixelSize.x, rule.m_resolution.x, 1) && DELTALESSTHAN(mode->pixelSize.y, rule.m_resolution.y, 1)) {
                if (rule.m_refreshRate <= 0.F || DELTALESSTHAN(mode->refreshRate / 1000.f, rule.m_refreshRate, 1))
                    matchingModes.push_back(mode);
            }
        }

        std::ranges::sort(matchingModes, [&](const auto& a, const auto& b) {
            if (rule.m_refreshRate <= 0.F)
                return a->refreshRate > b->refreshRate;
            return std::abs((a->refreshRate / 1000.f) - rule.m_refreshRate) < std::abs((b->refreshRate / 1000.f) - rule.m_refreshRate);
        });

        for (const auto& mode : matchingModes) {
            if (runTest(mode, false))
                return true;
        }

        const auto refreshRate =
            (m_output->getBackend() && m_output->getBackend()->type() == Aquamarine::eBackendType::AQ_BACKEND_DRM) ? sc<unsigned int>(rule.m_refreshRate * 1000.f) : 0U;
        auto customMode = makeShared<Aquamarine::SOutputMode>(Aquamarine::SOutputMode{.pixelSize = rule.m_resolution, .refreshRate = refreshRate});
        return runTest(customMode, true);
    }

    if (m_output->preferredMode())
        requestedModes.push_back(m_output->preferredMode());

    if (rule.m_resolution == Vector2D()) {
        requestedModes = m_output->modes;
        if (requestedModes.size() > 3)
            requestedModes.erase(requestedModes.begin() + 3, requestedModes.end());
        std::ranges::reverse(requestedModes.begin(), requestedModes.end());

        if (m_output->preferredMode())
            requestedModes.push_back(m_output->preferredMode());
    } else if (rule.m_resolution == Vector2D(-1, -1)) {
        addBest3Modes([](auto const& a, auto const& b) {
            if (std::round(a->refreshRate) > std::round(b->refreshRate))
                return true;
            if (DELTALESSTHAN(sc<float>(a->refreshRate), sc<float>(b->refreshRate), 1.F) && a->pixelSize.x > b->pixelSize.x && a->pixelSize.y > b->pixelSize.y)
                return true;
            return false;
        });
    } else if (rule.m_resolution == Vector2D(-1, -2)) {
        addBest3Modes([](auto const& a, auto const& b) {
            if (a->pixelSize.x > b->pixelSize.x && a->pixelSize.y > b->pixelSize.y)
                return true;
            if (DELTALESSTHAN(a->pixelSize.x, b->pixelSize.x, 1) && DELTALESSTHAN(a->pixelSize.y, b->pixelSize.y, 1) &&
                std::round(a->refreshRate) > std::round(b->refreshRate))
                return true;
            return false;
        });
    } else if (rule.m_resolution == Vector2D(-1, -3)) {
        addBest3Modes([](auto const& a, auto const& b) {
            if (a->pixelSize.x > b->pixelSize.x)
                return true;
            if (a->pixelSize.x == b->pixelSize.x && std::round(a->refreshRate) > std::round(b->refreshRate))
                return true;
            return false;
        });
    }

    for (auto const& mode : requestedModes | std::views::reverse) {
        if (runTest(mode, false))
            return true;
    }

    for (auto const& mode : m_output->modes) {
        if (runTest(mode, false))
            return true;
    }

    return false;
}

void CMonitor::scheduleModeRetry() {
    static constexpr int  MAX_MODE_RETRIES = 3;
    static constexpr auto RETRY_DELAY      = std::chrono::seconds(1);

    if (m_modeRetryTimer || m_modeRetryCount >= MAX_MODE_RETRIES)
        return;

    m_modeRetryCount++;

    LOG(Log::WARN, "Monitor {} failed to find a valid mode, retrying in 1s ({}/{})", m_name, m_modeRetryCount, MAX_MODE_RETRIES);

    m_modeRetryTimer = makeShared<EventLoop::CEventLoopTimer>(
        RETRY_DELAY,
        [self = m_self](SP<EventLoop::CEventLoopTimer>, void*) {
            const auto PMONITOR = self.lock();
            if (!PMONITOR)
                return;

            PMONITOR->m_modeRetryTimer.reset();

            if (!PMONITOR->m_output || !PMONITOR->m_enabled)
                return;

            auto rule = PMONITOR->m_activeMonitorRule;
            PMONITOR->applyMonitorRule(std::move(rule));
        },
        nullptr);
    EventLoop::mgr()->addTimer(m_modeRetryTimer);
}

void CMonitor::clearModeRetry() {
    m_modeRetryCount = 0;

    if (!m_modeRetryTimer)
        return;

    m_modeRetryTimer->cancel();
    EventLoop::mgr()->removeTimer(m_modeRetryTimer);
    m_modeRetryTimer.reset();
}

void CMonitor::scheduleFrame(Aquamarine::IOutput::scheduleFrameReason reason) {
    if (!Core::compositor() || !Core::compositor()->m_aqBackend)
        return;

    if ((Core::compositor()->m_aqBackend->hasSession() && !Core::compositor()->m_aqBackend->session->active) || !Core::compositor()->m_sessionActive)
        return;

    if (!m_enabled)
        return;

    if (m_vrrActive && m_output && m_output->vrrCapable && m_output->state->state().adaptiveSync) {
        if (reason == Aquamarine::IOutput::AQ_SCHEDULE_DAMAGE || reason == Aquamarine::IOutput::AQ_SCHEDULE_CLIENT_UNKNOWN) {
            m_vrrLastDriverCommit = Time::steadyNow();
        } else if (reason == Aquamarine::IOutput::AQ_SCHEDULE_CURSOR_MOVE || reason == Aquamarine::IOutput::AQ_SCHEDULE_CURSOR_SHAPE) {
            static auto PMINRR       = CConfigValue<Config::INTEGER>("cursor:min_refresh_rate");
            const auto  now          = Time::steadyNow();
            const bool  driverActive = m_vrrLastDriverCommit != Time::steady_tp{} && (now - m_vrrLastDriverCommit) < std::chrono::milliseconds(100);
            if (driverActive && *PMINRR > 0 && m_lastPresentationTimer.getMillis() < 1000.0f / *PMINRR)
                return;
        }
    }

    if (m_renderingActive)
        m_pendingFrame = true;

    m_output->scheduleFrame(reason);
}

void CMonitor::addDamage(const pixman_region32_t* rg) {
    if (m_cursorZoom->value() != 1.f && State::monitorState()->query().vec(Pointer::mgr()->untransformedPosition()).run() == m_self) {
        m_damage.damageEntire();
        scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_DAMAGE);
    } else if (m_damage.damage(rg))
        scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_DAMAGE);
}

void CMonitor::addDamage(const CRegion& rg) {
    addDamage(const_cast<CRegion*>(&rg)->pixman());
}

void CMonitor::addDamage(const CBox& box) {
    if (m_cursorZoom->value() != 1.f && State::monitorState()->query().vec(Pointer::mgr()->untransformedPosition()).run() == m_self) {
        m_damage.damageEntire();
        scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_DAMAGE);
        return;
    }

    if (m_damage.damage(box))
        scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_DAMAGE);
}

bool CMonitor::shouldSkipScheduleFrameOnMouseEvent() {
    static auto PNOBREAK = CConfigValue<Config::INTEGER>("cursor:no_break_fs_vrr");
    static auto PMINRR   = CConfigValue<Config::INTEGER>("cursor:min_refresh_rate");

    // skip scheduling extra frames for fullsreen apps with vrr
    const auto FULLSCREEN_WINDOW  = Fullscreen::controller()->getFullscreenWindow(m_self.lock());
    const bool shouldRenderCursor = Render::renderer()->shouldRenderCursor();
    const bool noBreak            = FULLSCREEN_WINDOW && (*PNOBREAK == 1 || (*PNOBREAK == 2 && FULLSCREEN_WINDOW->getContentType() == CONTENT_TYPE_GAME));
    const bool shouldSkip         = (!shouldRenderCursor || noBreak) && m_output->state->state().adaptiveSync;

    // keep requested minimum refresh rate
    if (shouldSkip && *PMINRR && m_lastPresentationTimer.getMillis() > 1000.0f / *PMINRR) {
        // damage whole screen because some previous cursor box damages were skipped
        m_damage.damageEntire();
        return false;
    }

    return shouldSkip;
}

bool CMonitor::isMirror() {
    return m_mirrorOf != nullptr;
}

MONITORID CMonitor::id() const {
    return m_id;
}

std::string_view CMonitor::name() const {
    return m_name;
}

std::string_view CMonitor::description() const {
    return m_description;
}

std::string_view CMonitor::shortDescription() const {
    return m_shortDescription;
}

bool CMonitor::matchesStaticSelector(std::string_view selector) const {
    if (selector.starts_with("desc:")) {
        // match by description
        const auto DESCRIPTIONSELECTOR = trim(selector.substr(5));

        return m_description.starts_with(DESCRIPTIONSELECTOR) || m_shortDescription.starts_with(DESCRIPTIONSELECTOR);
    } else {
        // match by selector
        return m_name == selector;
    }
}

Vector2D CMonitor::position() const {
    return m_position;
}

Vector2D CMonitor::size() const {
    return m_size;
}

Vector2D CMonitor::pixelSize() const {
    return m_pixelSize;
}

Vector2D CMonitor::transformedSize() const {
    return m_transformedSize;
}

float CMonitor::scale() const {
    return m_scale;
}

Hyprutils::Math::eTransform CMonitor::transform() const {
    return Math::wlTransformToHyprutils(m_transform);
}

bool CMonitor::enabled() const {
    return m_enabled;
}

bool CMonitor::hasOutput() const {
    return !!m_output;
}

SP<Aquamarine::IOutput> CMonitor::output() const {
    return m_output;
}

std::optional<Vector2D> CMonitor::explicitPosition() const {
    if (m_activeMonitorRule.m_offset == Vector2D{-INT32_MAX, -INT32_MAX})
        return {};

    return m_activeMonitorRule.m_offset;
}

Config::eAutoDirs CMonitor::autoDirection() const {
    return m_activeMonitorRule.m_autoDir;
}

Vector2D CMonitor::xwaylandPosition() const {
    return m_xwaylandPosition;
}

float CMonitor::xwaylandScale() const {
    return m_xwaylandScale;
}

void CMonitor::setXWaylandPosition(const Vector2D& pos) {
    m_xwaylandPosition = pos;
}

void CMonitor::setXWaylandScale(float scale_) {
    m_xwaylandScale = scale_;
}

void CMonitor::setMirror(const std::string& mirrorOf) {
    if (mirrorOf.empty() && !m_mirrorOf)
        return;

    const auto PMIRRORMON = State::monitorState()->query().relativeTo(Desktop::focusState()->monitor()).configString(mirrorOf).run();

    if (PMIRRORMON == m_mirrorOf)
        return;

    if (PMIRRORMON && PMIRRORMON->isMirror()) {
        LOG(Log::ERR, "Cannot mirror a mirror!");
        return;
    }

    if (PMIRRORMON == m_self) {
        LOG(Log::ERR, "Cannot mirror self!");
        return;
    }

    if (!PMIRRORMON) {
        // disable mirroring

        if (m_mirrorOf) {
            std::erase(m_mirrorOf->m_mirrors, m_self);

            // unlock software for mirrored monitor
            Pointer::mgr()->unlockSoftwareForMonitor(m_mirrorOf.lock());
        }

        m_mirrorOf.reset();

        State::Workspace::monitorConnected(m_self.lock());
    } else {
        PHLMONITOR BACKUPMON = nullptr;
        for (auto const& m : State::monitorState()->monitors()) {
            if (m.get() != this) {
                BACKUPMON = m;
                break;
            }
        }

        // move all the WS
        std::vector<PHLWORKSPACE> wspToMove;
        for (auto const& w : State::Workspace::state()->workspaces()) {
            if (w->m_monitor == m_self || !w->m_monitor)
                wspToMove.emplace_back(w.lock());
        }

        for (auto const& w : wspToMove) {
            State::Workspace::placementController()->moveWorkspaceToMonitor(w, BACKUPMON);
            Animation::Workspace::startAnimation(w, Animation::Workspace::ANIMATION_TYPE_IN, true, true);
        }

        m_activeWorkspace.reset();

        m_position = PMIRRORMON->m_position;

        m_mirrorOf = PMIRRORMON;

        m_mirrorOf->m_mirrors.push_back(m_self);
#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
        clearActiveOverlay(false);
        m_mirrorOf->clearActiveOverlay(true);
#endif

        Desktop::focusState()->rawMonitorFocus(State::monitorState()->monitors().front());

        // Software lock mirrored monitor
        Pointer::mgr()->lockSoftwareForMonitor(PMIRRORMON);
    }

    m_events.modeChanged.emit();
    Event::bus()->m_events.monitor.layoutChanged.emit();
}

float CMonitor::getDefaultScale() {
    if (!m_output)
        return 1;

    static constexpr double MMPERINCH = 25.4;

    const auto              DIAGONALPX = sqrt(pow(m_pixelSize.x, 2) + pow(m_pixelSize.y, 2));
    const auto              DIAGONALIN = sqrt(pow(m_output->physicalSize.x / MMPERINCH, 2) + pow(m_output->physicalSize.y / MMPERINCH, 2));

    const auto              PPI = DIAGONALPX / DIAGONALIN;

    if (PPI > 200 /* High PPI, 2x*/)
        return 2;
    else if (PPI > 140 /* Medium PPI, 1.5x*/)
        return 1.5;
    return 1;
}

static bool shouldWraparound(const Workspace::WorkspaceIDContainer id1, const Workspace::WorkspaceIDContainer id2) {
    static auto PWORKSPACEWRAPAROUND = CConfigValue<Config::BOOL>("animations:workspace_wraparound");

    if (!*PWORKSPACEWRAPAROUND)
        return false;

    int64_t lowestID  = INT64_MAX;
    int64_t highestID = INT64_MIN;

    for (auto const& w : State::Workspace::state()->workspaces()) {
        const auto ID = w->numberedID();
        if (!ID)
            continue;
        lowestID  = std::min(sc<int64_t>(*ID), lowestID);
        highestID = std::max(sc<int64_t>(*ID), highestID);
    }

    return std::min(id1, id2) == lowestID && std::max(id1, id2) == highestID;
}

void CMonitor::changeWorkspace(const PHLWORKSPACE& pWorkspace, eWorkspaceChangeProps flag) {
    if (!pWorkspace)
        return;

    if (pWorkspace->type() == Workspace::eWorkspaceType::SPECIAL) {
        if (m_activeSpecialWorkspace != pWorkspace) {
            LOG(Log::DEBUG, "changeworkspace on special, togglespecialworkspace to {}", pWorkspace->addressableName());
            setSpecialWorkspace(pWorkspace, flag);
        }
        return;
    }

    if (pWorkspace == m_activeWorkspace)
        return;

    auto constraintGuard = Input::mgr()->pointerConstraints().suspend();

    if (!(flag & WORKSPACE_CHANGE_INTERNAL)) {
        Input::mgr()->m_emptyFocusCursorSet = false;
        Input::mgr()->releaseAllMouseButtons();
    }

    const auto POLDWORKSPACE = m_activeWorkspace;
    m_activeWorkspace        = pWorkspace;

    if (POLDWORKSPACE) {
        POLDWORKSPACE->setVisible(false);
        POLDWORKSPACE->m_events.activeChanged.emit();
    }

    pWorkspace->setVisible(true);

    if (!(flag & WORKSPACE_CHANGE_INTERNAL)) {
        const auto NEW_ID     = pWorkspace->numberedID();
        const auto OLD_ID     = POLDWORKSPACE ? POLDWORKSPACE->numberedID() : std::nullopt;
        const auto ANIMTOLEFT = NEW_ID && OLD_ID && (shouldWraparound(*NEW_ID, *OLD_ID) ^ (*NEW_ID > *OLD_ID));
        const auto ANIMSTYLE  = pWorkspace->m_animationStyle;
        if (POLDWORKSPACE)
            Animation::Workspace::startAnimation(POLDWORKSPACE, Animation::Workspace::ANIMATION_TYPE_OUT, ANIMTOLEFT, false, ANIMSTYLE);
        Animation::Workspace::startAnimation(pWorkspace, Animation::Workspace::ANIMATION_TYPE_IN, ANIMTOLEFT, false, ANIMSTYLE);

        // move pinned windows
        for (auto const& w : Desktop::windowState()->windows()) {
            if (w->m_workspace == POLDWORKSPACE && (w->m_state & WINDOW_STATE_PINNED))
                w->layoutTarget()->assignToSpace(pWorkspace->space());
        }

        if (!(flag & WORKSPACE_CHANGE_NO_FOCUS) && !Desktop::focusState()->monitor()->m_activeSpecialWorkspace &&
            !(Desktop::focusState()->window() && (Desktop::focusState()->window()->m_state & WINDOW_STATE_PINNED) && Desktop::focusState()->window()->m_monitor == m_self)) {
            static auto PFOLLOWMOUSE = CConfigValue<Config::INTEGER>("input:follow_mouse");

            auto        pWindow = pWorkspace->getLastFocusedWindow();

            if (!pWindow) {
                if (*PFOLLOWMOUSE == 1)
                    pWindow = Desktop::viewState()->hitTest().windowAt(Input::mgr()->getMouseCoordsInternal(),
                                                                       Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS | Desktop::View::ALLOW_FLOATING);

                if (!pWindow)
                    pWindow = pWorkspace->getFocusCandidate();
            }

            Desktop::focusState()->fullWindowFocus(pWindow,
                                                   (flag & WORKSPACE_CHANGE_WINDOW_FOCUS_CHANGE) ?
                                                       static_cast<Desktop::eFocusReason>(Desktop::FOCUS_REASON_WORKSPACE_CHANGE | Desktop::FOCUS_REASON_SWITCH_TO_WINDOW_HARD) :
                                                       Desktop::FOCUS_REASON_WORKSPACE_CHANGE);
        }

        if (!(flag & WORKSPACE_CHANGE_NO_MOUSE_MOVE))
            Input::mgr()->simulateMouseMovement();

        Layout::mgr()->recalculateMonitor(m_self.lock(), Layout::CLayoutManager::RECALCULATE_MONITOR_REASON_WORKSPACE_CHANGE);

        if (!(flag & WORKSPACE_CHANGE_NO_FOCUS)) {
            IPC::Socket2::sock()->postEvent({"workspace", pWorkspace->addressableName()});
            IPC::Socket2::sock()->postEvent({"workspacev2", std::format("{},{}", pWorkspace->addressableName(), pWorkspace->displayName())});
            Event::bus()->m_events.workspace.active.emit(pWorkspace);
        }
    }

    // Reset layer surfaces state on workspace change
    for (auto const& ls : Desktop::layerState()->layers()) {
        if (ls->m_monitor == m_self)
            ls->m_flags &= ~LAYER_FLAG_ABOVE_FULLSCREEN;
    }

    pWorkspace->m_events.activeChanged.emit();

    if (!(flag & WORKSPACE_CHANGE_INTERNAL) && m_frameScheduler)
        m_frameScheduler->notifyHeavyTransition();

    Render::renderer()->damageMonitor(m_self.lock());

    Animation::Workspace::setFullscreenFadeAnimation(
        pWorkspace, Fullscreen::controller()->hasFullscreen(pWorkspace) ? Animation::Workspace::ANIMATION_TYPE_IN : Animation::Workspace::ANIMATION_TYPE_OUT);

    Config::monitorRuleMgr()->ensureVRR(m_self.lock());

    Desktop::globalWindowController()->updateSuspendedStates();

    if (m_activeSpecialWorkspace)
        Animation::Workspace::setFullscreenFadeAnimation(m_activeSpecialWorkspace,
                                                         Fullscreen::controller()->hasFullscreen(m_activeSpecialWorkspace) ? Animation::Workspace::ANIMATION_TYPE_IN :
                                                                                                                             Animation::Workspace::ANIMATION_TYPE_OUT);
}

void CMonitor::setSpecialWorkspaceVisualState(bool active) {
    static auto PDIMSPECIAL  = CConfigValue<Config::FLOAT>("decoration:dim_special");
    static auto PBLURSPECIAL = CConfigValue<Config::BOOL>("decoration:blur:special");
    static auto PBLUR        = CConfigValue<Config::BOOL>("decoration:blur:enabled");

    const auto  ANIM = active ? "specialWorkspaceIn" : "specialWorkspaceOut";

    m_specialFade->setConfig(Config::animationTree()->getAnimationPropertyConfig(ANIM));
    *m_specialFade = active ? 1.F : 0.F;
    m_specialDim->setConfig(Config::animationTree()->getAnimationPropertyConfig(ANIM));
    *m_specialDim = active ? *PDIMSPECIAL : 0.F;
    m_specialBlur->setConfig(Config::animationTree()->getAnimationPropertyConfig(ANIM));
    *m_specialBlur = active && *PBLURSPECIAL && *PBLUR ? 1.F : 0.F;
}

void CMonitor::setSpecialWorkspace(const PHLWORKSPACE& pWorkspace, eWorkspaceChangeProps flag) {
    if (m_activeSpecialWorkspace == pWorkspace)
        return;

    const auto POLDSPECIAL = m_activeSpecialWorkspace;

    setSpecialWorkspaceVisualState(!!pWorkspace);

    Render::renderer()->damageMonitor(m_self.lock());

    auto constraintGuard = Input::mgr()->pointerConstraints().suspend();

    if (!pWorkspace) {
        // remove special if exists
        if (m_activeSpecialWorkspace) {
            m_activeSpecialWorkspace->setVisible(false);
            Animation::Workspace::startAnimation(m_activeSpecialWorkspace, Animation::Workspace::ANIMATION_TYPE_OUT, false, false, m_activeSpecialWorkspace->m_animationStyle);
            IPC::Socket2::sock()->postEvent({"activespecial", std::format(",{}", m_name)});
            IPC::Socket2::sock()->postEvent({"activespecialv2", std::format(",,{}", m_name)});

            // Reset layer surface state when closing special workspace
            for (auto const& ls : Desktop::layerState()->layers()) {
                if (ls->m_monitor == m_self)
                    ls->m_flags &= ~LAYER_FLAG_ABOVE_FULLSCREEN;
            }
        }
        m_activeSpecialWorkspace.reset();

        if (POLDSPECIAL)
            POLDSPECIAL->m_events.activeChanged.emit();

        Layout::mgr()->recalculateMonitor(m_self.lock(), Layout::CLayoutManager::RECALCULATE_MONITOR_REASON_TOGGLE_SPECIAL_WORKSPACE);

        if (!((flag & WORKSPACE_CHANGE_NO_FOCUS) && Desktop::focusState()->monitor() != m_self) &&
            !(Desktop::focusState()->window() && (Desktop::focusState()->window()->m_state & WINDOW_STATE_PINNED) && Desktop::focusState()->window()->m_monitor == m_self)) {
            if (const auto PLAST = m_activeWorkspace->getLastFocusedWindow(); PLAST)
                Desktop::focusState()->fullWindowFocus(
                    PLAST,
                    (flag & WORKSPACE_CHANGE_WINDOW_FOCUS_CHANGE) ?
                        static_cast<Desktop::eFocusReason>(Desktop::FOCUS_REASON_TOGGLE_SPECIAL_WORKSPACE | Desktop::FOCUS_REASON_SWITCH_TO_WINDOW_HARD) :
                        Desktop::FOCUS_REASON_TOGGLE_SPECIAL_WORKSPACE);
            else
                Input::mgr()->refocus();
        }

        Animation::Workspace::setFullscreenFadeAnimation(
            m_activeWorkspace, Fullscreen::controller()->hasFullscreen(m_activeWorkspace) ? Animation::Workspace::ANIMATION_TYPE_IN : Animation::Workspace::ANIMATION_TYPE_OUT);

        Config::monitorRuleMgr()->ensureVRR(m_self.lock());

        Desktop::globalWindowController()->updateSuspendedStates();

        Event::bus()->m_events.workspace.specialActive.emit(nullptr, m_self.lock());

        return;
    }

    if (m_activeSpecialWorkspace) {
        m_activeSpecialWorkspace->setVisible(false);
        Animation::Workspace::startAnimation(m_activeSpecialWorkspace, Animation::Workspace::ANIMATION_TYPE_OUT, false, false, pWorkspace->m_animationStyle);
    }

    bool wasActive = false;
    //close if open elsewhere
    const auto PMONITOR = pWorkspace->m_monitor.lock();

    if (PMONITOR && PMONITOR->m_activeSpecialWorkspace == pWorkspace) {
        PMONITOR->setSpecialWorkspaceVisualState(false);
        PMONITOR->m_activeSpecialWorkspace.reset();
        Layout::mgr()->recalculateMonitor(PMONITOR, Layout::CLayoutManager::RECALCULATE_MONITOR_REASON_TOGGLE_SPECIAL_WORKSPACE);
        Render::renderer()->damageMonitor(PMONITOR);
        if ((flag & WORKSPACE_CHANGE_NO_FOCUS) &&
            (Desktop::focusState()->monitor() == PMONITOR &&
             !(Desktop::focusState()->window() && (Desktop::focusState()->window()->m_state & WINDOW_STATE_PINNED) && Desktop::focusState()->window()->m_monitor == PMONITOR))) {
            // leave focus behind
            if (const auto PLAST = PMONITOR->m_activeWorkspace->getLastFocusedWindow(); PLAST)
                Desktop::focusState()->fullWindowFocus(PLAST, Desktop::FOCUS_REASON_TOGGLE_SPECIAL_WORKSPACE);
            else
                Input::mgr()->refocus();
        }
        IPC::Socket2::sock()->postEvent({"activespecial", std::format(",{}", PMONITOR->m_name)});
        IPC::Socket2::sock()->postEvent({"activespecialv2", std::format(",,{}", PMONITOR->m_name)});

        // Reset layer surfaces state on the old monitor when special workspace is stolen
        for (auto const& ls : Desktop::layerState()->layers()) {
            if (ls->m_monitor == PMONITOR)
                ls->m_flags &= ~LAYER_FLAG_ABOVE_FULLSCREEN;
        }

        const auto PACTIVEWORKSPACE = PMONITOR->m_activeWorkspace;
        Animation::Workspace::setFullscreenFadeAnimation(PACTIVEWORKSPACE,
                                                         PACTIVEWORKSPACE && Fullscreen::controller()->hasFullscreen(PACTIVEWORKSPACE) ? Animation::Workspace::ANIMATION_TYPE_IN :
                                                                                                                                         Animation::Workspace::ANIMATION_TYPE_OUT);

        wasActive = true;
    }

    // open special
    pWorkspace->m_monitor    = m_self;
    m_activeSpecialWorkspace = pWorkspace;
    m_activeSpecialWorkspace->setVisible(true);

    // Reset layer surface state when opening special workspace
    for (auto const& ls : Desktop::layerState()->layers()) {
        if (ls->m_monitor == m_self)
            ls->m_flags &= ~LAYER_FLAG_ABOVE_FULLSCREEN;
    }

    if (POLDSPECIAL)
        POLDSPECIAL->m_events.activeChanged.emit();

    if (PMONITOR != m_self)
        pWorkspace->m_events.monitorChanged.emit();

    if (!wasActive)
        pWorkspace->m_events.activeChanged.emit();

    if (!wasActive)
        Animation::Workspace::startAnimation(pWorkspace, Animation::Workspace::ANIMATION_TYPE_IN, true, false, pWorkspace->m_animationStyle);

    for (auto const& w : Desktop::windowState()->windows()) {
        if (w->m_workspace == pWorkspace) {
            w->m_monitor = m_self;
            w->updateSurfaceScaleTransformDetails();
            w->presentation().setAnimationsToMove();

            const auto MIDDLE = w->middle();
            if (w->isFloating() && VECNOTINRECT(MIDDLE, m_position.x, m_position.y, m_position.x + m_size.x, m_position.y + m_size.y) && !w->backend().traits().overrideRedirect) {
                // if it's floating and the middle isn't on the current mon, move it to the center
                const auto PMONFROMMIDDLE = State::monitorState()->query().vec(MIDDLE).run();
                Vector2D   pos            = w->position(Desktop::View::IGeometric::GEOMETRIC_GOAL);
                if (VECNOTINRECT(MIDDLE, PMONFROMMIDDLE->m_position.x, PMONFROMMIDDLE->m_position.y, PMONFROMMIDDLE->m_position.x + PMONFROMMIDDLE->m_size.x,
                                 PMONFROMMIDDLE->m_position.y + PMONFROMMIDDLE->m_size.y)) {
                    // not on any monitor, center
                    pos = middle() - w->size(Desktop::View::IGeometric::GEOMETRIC_GOAL) / 2.f;
                } else
                    pos = pos - PMONFROMMIDDLE->m_position + m_position;

                w->layoutTarget()->setPositionGlobal(CBox{pos, w->layoutTarget()->position().size()});
            }
        }
    }

    Layout::mgr()->recalculateMonitor(m_self.lock(), Layout::CLayoutManager::RECALCULATE_MONITOR_REASON_TOGGLE_SPECIAL_WORKSPACE);

    if (!(flag & WORKSPACE_CHANGE_NO_FOCUS) ||
        (Desktop::focusState()->monitor() == m_self &&
         !(Desktop::focusState()->window() && (Desktop::focusState()->window()->m_state & WINDOW_STATE_PINNED) && Desktop::focusState()->window()->m_monitor == m_self))) {
        // focus the workspace we just moved
        if (const auto PLAST = pWorkspace->getLastFocusedWindow(); PLAST)
            Desktop::focusState()->fullWindowFocus(
                PLAST,
                (flag & WORKSPACE_CHANGE_WINDOW_FOCUS_CHANGE) ?
                    static_cast<Desktop::eFocusReason>(Desktop::FOCUS_REASON_TOGGLE_SPECIAL_WORKSPACE | Desktop::FOCUS_REASON_SWITCH_TO_WINDOW_HARD) :
                    Desktop::FOCUS_REASON_TOGGLE_SPECIAL_WORKSPACE);
        else
            Input::mgr()->refocus();
    }

    IPC::Socket2::sock()->postEvent({"activespecial", std::format("{},{}", pWorkspace->addressableName(), m_name)});
    IPC::Socket2::sock()->postEvent({"activespecialv2", std::format("{},{},{}", pWorkspace->addressableName(), pWorkspace->displayName(), m_name)});

    Render::renderer()->damageMonitor(m_self.lock());

    Animation::Workspace::setFullscreenFadeAnimation(
        pWorkspace, Fullscreen::controller()->hasFullscreen(pWorkspace) ? Animation::Workspace::ANIMATION_TYPE_IN : Animation::Workspace::ANIMATION_TYPE_OUT);

    Config::monitorRuleMgr()->ensureVRR(m_self.lock());

    Desktop::globalWindowController()->updateSuspendedStates();

    Event::bus()->m_events.workspace.specialActive.emit(pWorkspace, m_self.lock());
}

PHLWORKSPACE CMonitor::getCurrentWorkspace() {
    const auto MONITOR = m_self.lock();
    if (!MONITOR)
        return nullptr;

    // Check special workspace first as it renders on top of regular workspaces
    if (MONITOR->m_activeSpecialWorkspace)
        return MONITOR->m_activeSpecialWorkspace;

    return MONITOR->m_activeWorkspace;
}

void CMonitor::moveTo(const Vector2D& pos) {
    if (m_position == pos)
        return;

    const auto OLD_POSITION = m_position;

    m_position = pos;
    markDirty(MONITOR_DIRTY_WORKAREA);

    if (OLD_POSITION == Vector2D{-1, -1})
        return;

    const auto DELTA = pos - OLD_POSITION;

    for (const auto& w : Desktop::windowState()->windows()) {
        if (!validMapped(w) || !w->isFloating() || w->m_monitor != m_self)
            continue;

        w->layoutTarget()->setPositionGlobal(w->layoutTarget()->position().translate(DELTA));
    }
}

void CMonitor::markDirty(uint32_t flags) {
    m_dirtyFlags |= flags;
    if (flags & MONITOR_DIRTY_LAYOUT)
        m_scheduledRecalc = true;
}

void CMonitor::clearDirty(uint32_t flags) {
    m_dirtyFlags &= ~flags;
    if (flags & MONITOR_DIRTY_LAYOUT)
        m_scheduledRecalc = false;
}

void CMonitor::flushDirty(uint32_t mask) {
    if (m_scheduledRecalc)
        m_dirtyFlags |= MONITOR_DIRTY_LAYOUT;

    uint32_t pending = m_dirtyFlags & mask;
    if (pending == MONITOR_DIRTY_NONE)
        return;

    const auto SELF = m_self.lock();
    if (!SELF) {
        clearDirty(mask);
        return;
    }

    if (pending & MONITOR_DIRTY_LAYERS) {
        m_dirtyFlags &= ~MONITOR_DIRTY_LAYERS;
        if (Render::renderer())
            Render::renderer()->arrangeLayersForMonitor(m_id);
        pending = m_dirtyFlags & mask;
    }

    if (pending & MONITOR_DIRTY_WORKAREA) {
        m_dirtyFlags &= ~MONITOR_DIRTY_WORKAREA;
        if (Layout::mgr()) {
            Layout::mgr()->invalidateMonitorGeometries(SELF);
            clearDirty(MONITOR_DIRTY_LAYOUT);
            return;
        }
        pending = m_dirtyFlags & mask;
    }

    if (pending & MONITOR_DIRTY_LAYOUT) {
        clearDirty(MONITOR_DIRTY_LAYOUT);
        if (m_activeWorkspace && m_activeWorkspace->space())
            m_activeWorkspace->space()->recalculate(Layout::RECALCULATE_REASON_RENDER_MONITOR);
    }
}

Vector2D CMonitor::middle() const {
    return m_position + m_size / 2.f;
}

const Mat3x3& CMonitor::getTransformMatrix() {
    return m_projMatrix;
}

const Mat3x3& CMonitor::getScaleMatrix() {
    return m_projOutputMatrix;
}

void CMonitor::updateMatrix() {
    m_projMatrix = Mat3x3::identity();
    if (m_transform != WL_OUTPUT_TRANSFORM_NORMAL)
        m_projMatrix.translate(m_pixelSize / 2.0).transform(Math::wlTransformToHyprutils(m_transform)).translate(-m_transformedSize / 2.0);

    m_projOutputMatrix = Mat3x3::outputProjection(m_pixelSize, HYPRUTILS_TRANSFORM_NORMAL);
}

CBox CMonitor::logicalBox() const {
    return {m_position, m_size};
}

CBox CMonitor::logicalBoxMinusReserved() const {
    return m_reservedArea.apply(logicalBox());
}

void CMonitor::scheduleDone() {
    if (m_doneScheduled)
        return;

    m_doneScheduled = true;

    EventLoop::mgr()->doLater([M = m_self] {
        if (!M) // if M is gone, we got destroyed, doesn't matter.
            return;

        if (!PROTO::outputs.contains(M->m_name))
            return;

        PROTO::outputs.at(M->m_name)->sendDone();
        M->m_doneScheduled = false;
    });
}

void CMonitor::setCTM(const Mat3x3& ctm_) {
    m_ctm        = ctm_;
    m_ctmUpdated = true;
    scheduleFrame(Aquamarine::IOutput::scheduleFrameReason::AQ_SCHEDULE_NEEDS_FRAME);
}

uint32_t CMonitor::isSolitaryBlocked(bool full) {
    uint32_t reasons = 0;

    if (m_windowTransaction && m_windowTransaction->hasPendingPresentation()) {
        reasons |= SC_TRANSFORM;
        if (!full)
            return reasons;
    }

    const auto PWORKSPACE = m_activeWorkspace;
    if (!PWORKSPACE) {
        reasons |= SC_WORKSPACE;
        return reasons;
    }

    // Monitor considers only FSMODE_FULLSCREEN as FS
    if (Fullscreen::controller()->getFullscreenModes(m_self.lock()).internal != Fullscreen::FSMODE_FULLSCREEN) {
        reasons |= SC_WINDOWED;
        if (!full)
            return reasons;
    }

    if (m_activeSpecialWorkspace) {
        reasons |= SC_SPECIAL;
        if (!full)
            return reasons;
    }

    if (Notification::overlay()->hasAny()) {
        reasons |= SC_NOTIFICATION;
        if (!full)
            return reasons;
    }

    if (ErrorOverlay::overlay()->active() && Desktop::focusState()->monitor() == m_self) {
        reasons |= SC_ERRORBAR;
        if (!full)
            return reasons;
    }

    if (SessionLock::mgr()->isSessionLocked()) {
        reasons |= SC_LOCK;
        if (!full)
            return reasons;
    }

    if (PROTO::data->dndActive()) {
        reasons |= SC_DND;
        if (!full)
            return reasons;
    }

    if (PWORKSPACE->m_alpha->value() != 1.f) {
        reasons |= SC_ALPHA;
        if (!full)
            return reasons;
    }

    if (PWORKSPACE->m_renderOffset->value() != Vector2D{}) {
        reasons |= SC_OFFSET;
        if (!full)
            return reasons;
    }

    const auto PCANDIDATE = Fullscreen::controller()->getFullscreenWindow(m_self.lock());

    if (!PCANDIDATE) {
        reasons |= SC_CANDIDATE;
        return reasons;
    }

    if (!PCANDIDATE->presentation().opaque()) {
        reasons |= SC_OPAQUE;
        if (!full)
            return reasons;
    }

    if (PCANDIDATE->size(Desktop::View::IGeometric::GEOMETRIC_CURRENT) != m_size || PCANDIDATE->position(Desktop::View::IGeometric::GEOMETRIC_CURRENT) != m_position ||
        PCANDIDATE->positionAnimation()->isBeingAnimated() || PCANDIDATE->sizeAnimation()->isBeingAnimated()) {
        reasons |= SC_TRANSFORM;
        if (!full)
            return reasons;
    }

    for (auto const& overlayls : m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY]) {
        if (overlayls->alpha()[LS_ALPHA_FADE]->goal() != 0.F) {
            reasons |= SC_OVERLAYS;
            if (!full)
                return reasons;
        }
    }

    for (auto const& fadeout : Desktop::fadingOutState()->fadeouts()) {
        if (!fadeout || fadeout->monitor() != m_self || fadeout->plane() < Desktop::eFadeoutPlane::FADEOUT_PLANE_WINDOW_OVER_FULLSCREEN)
            continue;

        reasons |= SC_FADEOUT;
        if (!full)
            return reasons;
    }

    for (auto const& w : Desktop::windowState()->windows()) {
        if (w == PCANDIDATE || !w->mapped() || !w->acceptsInput() || !w->alphaNonZero())
            continue;

        if (w->m_workspace == PCANDIDATE->m_workspace && w->isFloating() && w->isAllowedOverFullscreen() && w->presentation().visibleOnMonitor(m_self.lock())) {
            reasons |= SC_FLOAT;
            if (!full)
                return reasons;
        }
    }

    for (auto const& ws : State::Workspace::state()->workspaces()) {
        if (ws->m_alpha->value() <= 0.F || ws->type() != Workspace::eWorkspaceType::SPECIAL || ws->m_monitor != m_self)
            continue;

        reasons |= SC_WORKSPACES;
        if (!full)
            return reasons;
    }

    // check if it did not open any subsurfaces or shit
    if (!PCANDIDATE->getSolitaryResource())
        reasons |= SC_SURFACES;

    return reasons;
}

void CMonitor::recheckSolitary() {
    const auto prevSolitary = m_solitaryClient.lock();
    m_solitaryClient.reset(); // reset it, if we find one it will be set.

    const auto PWORKSPACE = m_activeWorkspace;
    if (!PWORKSPACE) {
        m_failedScanout.reset();
        return;
    }

    if (isSolitaryBlocked()) {
        m_failedScanout.reset();
        return;
    }

    m_solitaryClient = Fullscreen::controller()->getFullscreenWindow(m_self.lock());
    if (m_solitaryClient.lock() != prevSolitary)
        m_failedScanout.reset();
}

uint8_t CMonitor::isTearingBlocked(bool full) {
    uint8_t     reasons = 0;

    static auto PTEARINGENABLED = CConfigValue<Config::BOOL>("general:allow_tearing");

    if (!m_tearingState.nextRenderTorn) {
        reasons |= TC_NOT_TORN;
        if (!full)
            return reasons;
    }

    if (!*PTEARINGENABLED) {
        reasons |= TC_USER;
        if (!full) {
            LOG(Log::WARN, "Tearing commit requested but the master switch general:allow_tearing is off, ignoring");
            return reasons;
        }
    }

    if (CMonitorZoomController::zoomFactor(m_cursorZoom->value(), m_zoomAnimProgress->value(),
                                           m_self == State::monitorState()->query().vec(Pointer::mgr()->untransformedPosition()).run()) != 1.F) {
        reasons |= TC_ZOOM;
        if (!full) {
            LOG(Log::WARN, "Tearing commit requested but scale factor is not 1, ignoring");
            return reasons;
        }
    }

    if (!m_tearingState.canTear) {
        reasons |= TC_SUPPORT;
        if (!full) {
            LOG(Log::WARN, "Tearing commit requested but monitor doesn't support it, ignoring");
            return reasons;
        }
    }

    // TODO: remove this when kernel allows tearing + hw cursor updated
    if (Pointer::mgr()->hasVisibleHWCursor(m_self.lock()))
        reasons |= TC_HW_CURSOR;

    if (m_solitaryClient.expired()) {
        reasons |= TC_CANDIDATE;
        return reasons;
    }

    if (!m_solitaryClient->canBeTorn())
        reasons |= TC_WINDOW;

    return reasons;
}

void CMonitor::updateSurfaceScaleTransformDetails() {
    for (auto const& w : Desktop::windowState()->windows()) {
        if (w->m_monitor == m_self)
            w->updateSurfaceScaleTransformDetails();
    }

    for (auto const& lsl : m_layerSurfaceLayers) {
        for (auto const& ls : lsl) {
            ls->updateSurfaceScaleTransformDetails();
        }
    }
}

bool CMonitor::updateTearing() {
    m_tearingState.activelyTearing = !isTearingBlocked();
    m_tearingState.nextRenderTorn  = false;
    return m_tearingState.activelyTearing;
}

uint16_t CMonitor::isDSBlocked(bool full) {
    uint16_t    reasons        = 0;
    static auto PDIRECTSCANOUT = CConfigValue<Config::INTEGER>("render:direct_scanout");
    static auto PNONSHADER     = CConfigValue<Config::INTEGER>("render:non_shader_cm");
    const auto  PWORKSPACE     = m_activeWorkspace;

    if (m_windowTransaction && m_windowTransaction->hasPendingPresentation()) {
        reasons |= DS_BLOCK_TRANSFORM;
        if (!full)
            return reasons;
    }

    // Fast reject for the hot render path; full=true callers still collect
    // the remaining blockers for hyprctl/debug output below.
    if (!canAttemptDirectScanoutFast()) {
        reasons |= DS_BLOCK_CANDIDATE;
        if (!full)
            return reasons;
    }

    if (*PDIRECTSCANOUT == 0) {
        reasons |= DS_BLOCK_USER;
        if (!full)
            return reasons;
    }

    if (*PDIRECTSCANOUT == 2) {
        const auto FSWINDOW = Fullscreen::controller()->getFullscreenWindow(m_self.lock());

        if (!PWORKSPACE || !FSWINDOW || Fullscreen::controller()->getFullscreenModes(FSWINDOW).internal != Fullscreen::FSMODE_FULLSCREEN) {
            reasons |= DS_BLOCK_WINDOWED;
            if (!full)
                return reasons;
        } else if (FSWINDOW->getContentType() != CONTENT_TYPE_GAME) {
            reasons |= DS_BLOCK_CONTENT;
            if (!full)
                return reasons;
        }
    }

    if (!m_mirrors.empty() || isMirror()) {
        reasons |= DS_BLOCK_MIRROR;
        if (!full)
            return reasons;
    }

    if (Screenshare::mgr()->isOutputDSBlocked(m_self.lock())) {
        reasons |= DS_BLOCK_RECORD;
        if (!full)
            return reasons;
    }

    if (Pointer::mgr()->needsSoftwareCursorOn(m_self.lock())) {
        reasons |= DS_BLOCK_SW;
        if (!full)
            return reasons;
    }

    const auto PCANDIDATE = m_solitaryClient.lock();
    if (!PCANDIDATE) {
        reasons |= DS_BLOCK_CANDIDATE;
        return reasons;
    }

    if (PCANDIDATE->effects().blocksDirectScanout()) {
        reasons |= DS_BLOCK_TRANSFORM;
        if (!full)
            return reasons;
    }

    if (PCANDIDATE->m_ruleApplicator->noScreenShare().valueOrDefault() && Screenshare::mgr()->isOutputBeingCaptured(m_self.lock())) {
        reasons |= DS_BLOCK_NO_SCREEN_SHARE;
        if (!full)
            return reasons;
    }

    const auto PSURFACE = PCANDIDATE->getSolitaryResource();
    if (!PSURFACE || !PSURFACE->m_current.texture || !PSURFACE->m_current.buffer) {
        reasons |= DS_BLOCK_SURFACE;
        return reasons;
    }

#ifdef AQUAMARINE_HAS_PLANE_BOXES
    if (PSURFACE->m_current.transform != m_transform || PSURFACE->m_current.bufferSize.x < 1 || PSURFACE->m_current.bufferSize.y < 1 ||
        !computeScanoutBoxesForSurface(PCANDIDATE, PSURFACE).has_value()) {
        reasons |= DS_BLOCK_TRANSFORM;
        if (!full)
            return reasons;
    }
#else
    if (PSURFACE->m_current.bufferSize != m_pixelSize || PSURFACE->m_current.transform != m_transform) {
        reasons |= DS_BLOCK_TRANSFORM;
        if (!full)
            return reasons;
    }
#endif

    const auto params = PSURFACE->m_current.buffer->dmabuf();
    if (!params.success || !PSURFACE->m_current.texture->isDMA()) {
        reasons |= DS_BLOCK_DMA;
        if (!full)
            return reasons;
    } else if (NFormatUtils::isFormatYUV(params.format)) {
        const auto renderFormats = m_output ? m_output->getRenderFormats() : std::vector<Aquamarine::SDRMFormat>{};
        if (!isScanoutFormatModifierSupported(renderFormats, params.format, DRM_FORMAT_MOD_INVALID)) {
            reasons |= DS_BLOCK_DMA;
            if (!full)
                return reasons;
        }
    }

    const auto& CM           = PSURFACE->m_colorManagement;
    const bool  surfaceIsHDR = CM.valid() && CM->isHDR();

    if (CM.valid() && !CM->isScanoutable())
        reasons |= DS_BLOCK_CM; // block content the display can't decode
    else if (surfaceIsHDR != inHDR())
        reasons |= DS_BLOCK_CM; // block content that doesn't match the monitor's mode
    else if (*PNONSHADER != CM_NS_IGNORE) {
        if (!surfaceIsHDR && needsCM() && !canNoShaderCM(true))
            reasons |= DS_BLOCK_CM; // block SDR that needs CM while non-shader CM isn't available
        else if (surfaceIsHDR && CM->imageDescription().getPrimaries() != NColorPrimaries::BT2020)
            reasons |= DS_BLOCK_CM; // block HDR with primaries other than the signalled ones
    }

    return reasons;
}

bool Monitor::isScanoutFormatModifierSupported(std::span<const Aquamarine::SDRMFormat> formats, uint32_t drmFormat, uint64_t modifier) {
    for (const auto& fmt : formats) {
        if (fmt.drmFormat != drmFormat)
            continue;

        if (modifier == DRM_FORMAT_MOD_INVALID)
            return true;

        if (std::ranges::contains(fmt.modifiers, modifier))
            return true;
    }

    return false;
}

std::optional<SScanoutPlaneBoxes> Monitor::computeScanoutPlaneBoxes(const SScanoutPlaneBoxesInput& in) {
    if (in.bufferSize.x < 1.0 || in.bufferSize.y < 1.0 || in.monitorPixelSize.x < 1.0 || in.monitorPixelSize.y < 1.0 || in.monitorLogicalSize.x <= 0.0 ||
        in.monitorLogicalSize.y <= 0.0 || in.monitorScale <= 0.F)
        return std::nullopt;

    if (in.logicalDstBox.width <= 0.0 || in.logicalDstBox.height <= 0.0)
        return std::nullopt;

    constexpr double EPS = 1e-2;
    if (in.logicalDstBox.x < -EPS || in.logicalDstBox.y < -EPS || in.logicalDstBox.x + in.logicalDstBox.width > in.monitorLogicalSize.x + EPS ||
        in.logicalDstBox.y + in.logicalDstBox.height > in.monitorLogicalSize.y + EPS)
        return std::nullopt;

    CBox src;
    if (in.hasViewportSource) {
        if (in.viewportSource.width <= 0.0 || in.viewportSource.height <= 0.0)
            return std::nullopt;

        src                = in.viewportSource;
        const Vector2D trc = (in.surfaceTransform % 2 == 1) ? Vector2D{in.bufferSize.y, in.bufferSize.x} : in.bufferSize;
        src.scale(std::max(1, in.bufferScale));
        src.transform(Math::wlTransformToHyprutils(Math::invertTransform(in.surfaceTransform)), trc.x, trc.y);
    } else {
        src = CBox{{}, in.bufferSize};
    }

    const double sx0 = std::clamp(src.x, 0.0, in.bufferSize.x);
    const double sy0 = std::clamp(src.y, 0.0, in.bufferSize.y);
    const double sx1 = std::clamp(src.x + src.width, sx0, in.bufferSize.x);
    const double sy1 = std::clamp(src.y + src.height, sy0, in.bufferSize.y);
    src              = CBox{sx0, sy0, sx1 - sx0, sy1 - sy0};
    if (src.width < 1e-3 || src.height < 1e-3)
        return std::nullopt;

    CBox       dst;
    const bool coversFullMonitor = std::abs(in.logicalDstBox.x) <= EPS && std::abs(in.logicalDstBox.y) <= EPS &&
        std::abs(in.logicalDstBox.width - in.monitorLogicalSize.x) <= EPS && std::abs(in.logicalDstBox.height - in.monitorLogicalSize.y) <= EPS;

    if (coversFullMonitor) {
        dst = CBox{{}, in.monitorPixelSize};
    } else {
        dst = in.logicalDstBox;
        dst.scale(in.monitorScale);
        dst.round();
        const Vector2D transformedSize = (in.monitorTransform % 2 == 1) ? Vector2D{in.monitorPixelSize.y, in.monitorPixelSize.x} : in.monitorPixelSize;
        dst.transform(Math::wlTransformToHyprutils(Math::invertTransform(in.monitorTransform)), transformedSize.x, transformedSize.y);

        const double dx0 = std::clamp(std::round(dst.x), 0.0, in.monitorPixelSize.x);
        const double dy0 = std::clamp(std::round(dst.y), 0.0, in.monitorPixelSize.y);
        const double dx1 = std::clamp(std::round(dst.x + dst.width), dx0, in.monitorPixelSize.x);
        const double dy1 = std::clamp(std::round(dst.y + dst.height), dy0, in.monitorPixelSize.y);
        dst              = CBox{dx0, dy0, dx1 - dx0, dy1 - dy0};
        if (dst.width < 1.0 || dst.height < 1.0)
            return std::nullopt;
    }

    const bool fullSrc  = DELTALESSTHAN(src.x, 0.0, 1e-3) && DELTALESSTHAN(src.y, 0.0, 1e-3) && DELTALESSTHAN(src.width, in.bufferSize.x, 1e-3) &&
        DELTALESSTHAN(src.height, in.bufferSize.y, 1e-3);
    const bool fullDst  = DELTALESSTHAN(dst.x, 0.0, 1e-3) && DELTALESSTHAN(dst.y, 0.0, 1e-3) && DELTALESSTHAN(dst.width, in.monitorPixelSize.x, 1e-3) &&
        DELTALESSTHAN(dst.height, in.monitorPixelSize.y, 1e-3);
    const bool sameSize = DELTALESSTHAN(in.bufferSize.x, in.monitorPixelSize.x, 1e-3) && DELTALESSTHAN(in.bufferSize.y, in.monitorPixelSize.y, 1e-3);

    return SScanoutPlaneBoxes{
        .srcBox = src,
        .dstBox = dst,
        .custom = !fullSrc || !fullDst || !sameSize,
    };
}

std::optional<SScanoutPlaneBoxes> CMonitor::computeScanoutBoxesForSurface(const PHLWINDOW& candidate, const SP<CWLSurfaceResource>& surface) const {
    if (!candidate || !surface)
        return std::nullopt;

    const Vector2D winLocalPos = candidate->position(Desktop::View::IGeometric::GEOMETRIC_CURRENT) - m_position;
    CBox           logicalDstBox;

    if (!candidate->wlSurface() || surface == candidate->wlSurface()->resource()) {
        logicalDstBox = CBox{winLocalPos, candidate->size(Desktop::View::IGeometric::GEOMETRIC_CURRENT)};
    } else {
        Vector2D subPos;
        bool     foundSub = false;
        if (surface->m_role && surface->m_role->role() == SURFACE_ROLE_SUBSURFACE) {
            if (const auto subRole = dynamicPointerCast<CSubsurfaceRole>(surface->m_role); subRole && subRole->m_subsurface) {
                subPos   = subRole->m_subsurface->posRelativeToParent();
                foundSub = true;
            }
        }
        if (!foundSub && candidate->wlSurface()->resource()) {
            for (const auto& sub : candidate->wlSurface()->resource()->m_subsurfaces) {
                if (sub && sub->m_surface.lock() == surface) {
                    subPos   = sub->m_position;
                    foundSub = true;
                    break;
                }
            }
        }
        if (!foundSub)
            return std::nullopt;

        logicalDstBox = CBox{winLocalPos + subPos, surface->m_current.size};
    }

    return computeScanoutPlaneBoxes(SScanoutPlaneBoxesInput{
        .bufferSize         = surface->m_current.bufferSize,
        .bufferScale        = surface->m_current.scale,
        .surfaceTransform   = surface->m_current.transform,
        .hasViewportSource  = surface->m_current.viewport.hasSource,
        .viewportSource     = surface->m_current.viewport.source,
        .logicalDstBox      = logicalDstBox,
        .monitorLogicalSize = m_size,
        .monitorPixelSize   = m_pixelSize,
        .monitorTransform   = m_transform,
        .monitorScale       = m_scale,
    });
}

#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
bool Monitor::isOverlayCandidateEligible(const SOverlayEligibilityInput& in) {
    return in.configEnabled && in.hasOverlayPlanes && in.monitorEnabled && in.dpmsOn && !in.isMirror && !in.hasMirrors && !in.directScanoutActive && !in.sessionLocked &&
        !in.overviewActive && !in.outputCaptured && !in.multiGpu && !in.softwareCursor && !in.screenShaderActive && !in.hasRoundedCorners && !in.occluded && !in.hasEffectsOrBlur &&
        !in.hasPopups && in.opaque && in.isDmaBuf && in.formatSupported && in.transformMatches && in.colorManagementOk && in.insideMonitorBounds;
}

bool CMonitor::isActiveOverlaySurface(const SP<CWLSurfaceResource>& surface) const {
    return surface && m_activeOverlaySurface.lock() == surface;
}

bool CMonitor::hasActiveOverlay() const {
    return !m_activeOverlaySurface.expired();
}

void CMonitor::clearActiveOverlay(bool damagePrimary) {
    const bool hadOverlay = !m_activeOverlaySurface.expired() || !m_pendingOverlayBuffer.expired() || m_activeOverlayBox.has_value();
    const auto prevBox    = std::exchange(m_activeOverlayBox, std::nullopt);
    m_activeOverlaySurface.reset();
    m_pendingOverlayBuffer.reset();
    m_overlayInFence.reset();

    if (m_output && m_output->state)
        m_output->state->clearOverlayPlanes();

    if (hadOverlay && damagePrimary) {
        if (prevBox.has_value() && !prevBox->empty()) {
            CBox dmg = *prevBox;
            dmg.scale(m_scale);
            dmg.expand(2.0);
            dmg.round();
            m_damage.damage(dmg);
        } else {
            m_damage.damageEntire();
        }
    }
}

WP<IHLBuffer> CMonitor::takePendingOverlayBuffer() {
    auto pending = std::exchange(m_pendingOverlayBuffer, {});
    if (!m_output || !m_output->state || m_output->state->overlayPlanes().empty())
        return {};
    return pending;
}

bool Monitor::selectOverlayCandidate(CMonitor& monitor) {
    static auto POVERLAYPLANES = CConfigValue<Config::BOOL>("render:overlay_planes");
    static auto PDEBUGOVERLAY  = CConfigValue<Config::BOOL>("debug:overlay");
    static auto PDAMAGEBLINK   = CConfigValue<Config::BOOL>("debug:damage_blink");
    static auto PNONSHADER     = CConfigValue<Config::INTEGER>("render:non_shader_cm");
    static auto PSCREENSHADER  = CConfigValue<std::string>("decoration:screen_shader");

    const auto  MON                = monitor.m_self.lock();
    const auto& screenShaderPath   = *PSCREENSHADER;
    const bool  screenShaderActive = (!screenShaderPath.empty() && screenShaderPath != STRVAL_EMPTY) || (Render::renderer() && Render::renderer()->m_crashingInProgress);

    SOverlayEligibilityInput baseInput{
        .configEnabled       = *POVERLAYPLANES,
        .hasOverlayPlanes    = monitor.m_output && monitor.m_output->hasOverlayPlanes(),
        .monitorEnabled      = monitor.m_enabled,
        .dpmsOn              = monitor.m_dpmsStatus && monitor.m_dpmsBlackOpacity->value() == 0.F && !monitor.m_pendingDpmsAnimation,
        .isMirror            = monitor.isMirror(),
        .hasMirrors          = !monitor.m_mirrors.empty(),
        .directScanoutActive = monitor.m_directScanoutIsActive || !monitor.m_lastScanout.expired(),
        .sessionLocked       = SessionLock::mgr() && SessionLock::mgr()->isSessionLocked(),
        .overviewActive      = g_pMissionControl && MON && g_pMissionControl->shouldRender(MON),
        .outputCaptured      = Screenshare::mgr() && MON && (Screenshare::mgr()->isOutputBeingCaptured(MON) || Screenshare::mgr()->isOutputDSBlocked(MON)),
        .multiGpu            = monitor.isMultiGPU(),
        .softwareCursor      = Pointer::mgr() && MON && (Pointer::mgr()->softwareLockedFor(MON) || Pointer::mgr()->needsSoftwareCursorOn(MON)),
        .screenShaderActive  = screenShaderActive,
    };

    const bool extraBlocked = !MON || !monitor.m_activeWorkspace || monitor.m_activeSpecialWorkspace != nullptr || monitor.m_deferInitialCommit || *PDEBUGOVERLAY || *PDAMAGEBLINK ||
        monitor.m_cursorZoom->value() != 1.F || monitor.m_zoomAnimProgress->value() != 1.F || monitor.m_specialDim->value() != 0.F || monitor.m_specialBlur->value() != 0.F ||
        monitor.m_activeWorkspace->m_alpha->value() != 1.F || monitor.m_activeWorkspace->m_renderOffset->value() != Vector2D{} || (PROTO::data && PROTO::data->dndActive()) ||
        (Notification::overlay() && Notification::overlay()->hasAny()) ||
        (ErrorOverlay::overlay() && ErrorOverlay::overlay()->active() && Desktop::focusState() && Desktop::focusState()->monitor() == monitor.m_self) || !monitor.m_output ||
        !monitor.m_output->state || !monitor.m_output->state->state().buffer;

    if (extraBlocked || !isOverlayCandidateEligible(baseInput)) {
        monitor.clearActiveOverlay(true);
        return false;
    }

    if (Desktop::fadingOutState()) {
        for (const auto& fadeout : Desktop::fadingOutState()->fadeouts()) {
            if (fadeout && fadeout->monitor() == monitor.m_self) {
                monitor.clearActiveOverlay(true);
                return false;
            }
        }
    }

    const auto overlayFormats = monitor.m_output->getOverlayFormats();
    if (overlayFormats.empty()) {
        monitor.clearActiveOverlay(true);
        return false;
    }

    std::vector<CBox> occluders;
    std::vector<CBox> popupOccluders;
    const auto        collectPopups = [&](const SP<Desktop::View::CPopup>& head) {
        if (!head)
            return;
        head->breadthfirst(
            [&](SP<Desktop::View::CPopup> p, void*) {
                if (!p || !p->mapped() || !p->wlSurface() || !p->wlSurface()->resource())
                    return;
                const CBox popupLocalBox{p->coordsGlobal() - monitor.m_position, p->size()};
                if (!popupLocalBox.empty())
                    popupOccluders.push_back(popupLocalBox);
            },
            nullptr);
    };

    for (const auto layerIdx : {ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, ZWLR_LAYER_SHELL_V1_LAYER_TOP, ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND}) {
        for (const auto& ls : monitor.m_layerSurfaceLayers[layerIdx]) {
            if (!ls || !ls->mapped() || !ls->alphaNonZero())
                continue;
            if (layerIdx == ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY || layerIdx == ZWLR_LAYER_SHELL_V1_LAYER_TOP) {
                if (!ls->m_geometry.empty())
                    occluders.push_back(ls->m_geometry);
                const CBox curBox = ls->geometricBox(Desktop::View::IGeometric::GEOMETRIC_CURRENT);
                if (!curBox.empty())
                    occluders.push_back(curBox);
            }
            if (ls->popupTreeSize() > 0)
                collectPopups(ls->popupHead());
        }
    }

    if (Desktop::windowState()) {
        for (const auto& win : Desktop::windowState()->windows()) {
            if (!win || !win->mapped() || win->isHidden() || !win->alphaNonZero() || win->popupTreeSize() == 0)
                continue;
            if (win->m_workspace && !win->m_workspace->visible() && !(win->isFloating() && (win->m_state & WINDOW_STATE_PINNED)))
                continue;
            collectPopups(win->popupHead());
        }
    }

    std::vector<PHLWINDOW> orderedWindows;
    if (Desktop::windowState()) {
        const auto& allWindows = Desktop::windowState()->windows();
        const auto  ws         = monitor.m_activeWorkspace;
        const auto  fsWin      = Fullscreen::controller() ? Fullscreen::controller()->getPresentedFullscreenWindow(ws) : nullptr;

        auto        isVisibleOnMonitor = [&](const PHLWINDOW& w) {
            return w && w->mapped() && !w->isHidden() && w->alphaNonZero() && w->m_monitor == monitor.m_self &&
                (w->m_workspace == ws || (w->isFloating() && (w->m_state & WINDOW_STATE_PINNED)));
        };

        for (auto it = allWindows.rbegin(); it != allWindows.rend(); ++it) {
            const auto& w = *it;
            if (isVisibleOnMonitor(w) && w->isFloating() && (w->m_state & WINDOW_STATE_PINNED))
                orderedWindows.push_back(w);
        }

        if (fsWin) {
            for (auto it = allWindows.rbegin(); it != allWindows.rend(); ++it) {
                const auto& w = *it;
                if (w == fsWin || !isVisibleOnMonitor(w) || !w->isFloating() || (w->m_state & WINDOW_STATE_PINNED))
                    continue;
                if (w->presentation().shouldRenderOverFullscreen())
                    orderedWindows.push_back(w);
            }
            if (isVisibleOnMonitor(fsWin))
                orderedWindows.push_back(fsWin);
        } else if (Desktop::CWindowState::tiledAboveFloating(allWindows, ws)) {
            for (auto it = allWindows.rbegin(); it != allWindows.rend(); ++it) {
                const auto& w = *it;
                if (isVisibleOnMonitor(w) && !(w->isFloating() && (w->m_state & WINDOW_STATE_PINNED)))
                    orderedWindows.push_back(w);
            }
        } else {
            for (auto it = allWindows.rbegin(); it != allWindows.rend(); ++it) {
                const auto& w = *it;
                if (isVisibleOnMonitor(w) && w->isFloating() && !(w->m_state & WINDOW_STATE_PINNED))
                    orderedWindows.push_back(w);
            }

            const auto focused = Desktop::focusState() ? Desktop::focusState()->window() : nullptr;
            if (focused && isVisibleOnMonitor(focused) && !focused->isFloating())
                orderedWindows.push_back(focused);

            for (auto it = allWindows.rbegin(); it != allWindows.rend(); ++it) {
                const auto& w = *it;
                if (w == focused || !isVisibleOnMonitor(w) || w->isFloating())
                    continue;
                orderedWindows.push_back(w);
            }
        }
    }

    const auto isOccludedByAny = [&occluders](const CBox& box) {
        return std::ranges::any_of(occluders, [&box](const CBox& occ) { return occ.overlaps(box); });
    };

    for (const auto& w : orderedWindows) {
        const CBox winLocalBox{w->position(Desktop::View::IGeometric::GEOMETRIC_CURRENT) - monitor.m_position, w->size(Desktop::View::IGeometric::GEOMETRIC_CURRENT)};
        const CScopeGuard recordOccluder([&] {
            if (!winLocalBox.empty())
                occluders.push_back(winLocalBox);
        });

        const auto surf = w->getSolitaryResource();
        if (!surf || !surf->m_current.buffer || !surf->m_current.texture)
            continue;

        const auto planeBoxes = monitor.computeScanoutBoxesForSurface(w, surf);
        if (!planeBoxes)
            continue;

        CBox surfLocalBox = winLocalBox;
        if (w->wlSurface() && surf != w->wlSurface()->resource()) {
            if (surf->m_role && surf->m_role->role() == SURFACE_ROLE_SUBSURFACE) {
                if (const auto subRole = dynamicPointerCast<CSubsurfaceRole>(surf->m_role); subRole && subRole->m_subsurface)
                    surfLocalBox = CBox{winLocalBox.pos() + subRole->m_subsurface->posRelativeToParent(), surf->m_current.size};
            }
        }

        const auto params = surf->m_current.buffer->dmabuf();
        const bool isDma  = params.success && surf->m_current.texture->isDMA();

        const auto& cm           = surf->m_colorManagement;
        const bool  surfaceIsHDR = cm.valid() && cm->isHDR();
        bool        cmOk         = true;
        if (cm.valid() && !cm->isScanoutable())
            cmOk = false;
        else if (surfaceIsHDR != monitor.inHDR())
            cmOk = false;
        else if (*PNONSHADER != CM_NS_IGNORE) {
            if (!surfaceIsHDR && monitor.needsCM() && !monitor.canNoShaderCM(true))
                cmOk = false;
            else if (surfaceIsHDR && cm->imageDescription().getPrimaries() != NColorPrimaries::BT2020)
                cmOk = false;
        }

        const bool isFullFS    = Fullscreen::controller() && Fullscreen::controller()->isPresentedFullscreen(w, Fullscreen::FSMODE_FULLSCREEN);
        const bool hasRounding = !isFullFS && w->presentation().surfaceRounding().isRounded();
        const bool hasEffects  = w->effects().hasActiveTransformers() || w->effects().blocksDirectScanout() || w->positionAnimation()->isBeingAnimated() ||
            w->sizeAnimation()->isBeingAnimated() || w->m_ruleApplicator->dimAround().valueOrDefault();

        const bool popupOverlaps      = std::ranges::any_of(popupOccluders, [&surfLocalBox](const CBox& box) { return box.overlaps(surfLocalBox); });

        auto       candInput          = baseInput;
        candInput.hasRoundedCorners   = hasRounding;
        candInput.occluded            = isOccludedByAny(surfLocalBox);
        candInput.hasEffectsOrBlur    = hasEffects;
        candInput.hasPopups           = w->popupTreeSize() > 0 || popupOverlaps;
        candInput.opaque              = w->presentation().opaque() && surf->m_current.texture->m_opaque;
        candInput.isDmaBuf            = isDma;
        candInput.formatSupported     = isDma && isScanoutFormatModifierSupported(overlayFormats, params.format, params.modifier);
        candInput.transformMatches    = surf->m_current.transform == monitor.m_transform;
        candInput.colorManagementOk   = cmOk;
        candInput.insideMonitorBounds = surfLocalBox.x >= -0.5 && surfLocalBox.y >= -0.5 && surfLocalBox.x + surfLocalBox.width <= monitor.m_size.x + 0.5 &&
            surfLocalBox.y + surfLocalBox.height <= monitor.m_size.y + 0.5 && surfLocalBox.width >= 1.0 && surfLocalBox.height >= 1.0;

        if (!isOverlayCandidateEligible(candInput))
            continue;

        Aquamarine::eOutputColorRange colorRange = Aquamarine::AQ_OUTPUT_COLOR_RANGE_AUTO;
        if (surf->m_current.colorRepresentation.range == NColorManagement::CM_YCBCR_RANGE_FULL)
            colorRange = Aquamarine::AQ_OUTPUT_COLOR_RANGE_FULL;
        else if (surf->m_current.colorRepresentation.range == NColorManagement::CM_YCBCR_RANGE_LIMITED)
            colorRange = Aquamarine::AQ_OUTPUT_COLOR_RANGE_LIMITED;

        CFileDescriptor inFenceDup;
        if (surf->m_current.scanoutInFence.isValid() && !surf->m_current.scanoutInFence.isReadable()) {
            if (!monitor.m_output->supportsExplicit)
                continue;

            inFenceDup = surf->m_current.scanoutInFence.duplicate();
            if (!inFenceDup.isValid())
                continue;
        }

        Aquamarine::SOverlayPlaneState overlay{
            .buffer          = surf->m_current.buffer.m_buffer,
            .srcBox          = planeBoxes->srcBox,
            .dstBox          = planeBoxes->dstBox,
            .explicitInFence = inFenceDup.isValid() ? inFenceDup.get() : -1,
            .opacity         = 1.F,
            .colorRange      = colorRange,
            .zpos            = 1,
        };

        monitor.m_output->state->setOverlayPlanes({overlay});
        if (!monitor.m_output->test()) {
            monitor.m_output->state->clearOverlayPlanes();
            continue;
        }

        const auto prevSurf = monitor.m_activeOverlaySurface.lock();
        const auto prevBox  = monitor.m_activeOverlayBox;
        if (prevBox.has_value() && (prevSurf != surf || *prevBox != surfLocalBox)) {
            CBox dmg = *prevBox;
            dmg.scale(monitor.m_scale);
            dmg.expand(2.0);
            dmg.round();
            monitor.m_damage.damage(dmg);
        }

        monitor.m_activeOverlaySurface = surf;
        monitor.m_pendingOverlayBuffer = surf->m_current.buffer.m_buffer;
        monitor.m_activeOverlayBox     = surfLocalBox;
        monitor.m_overlayInFence       = std::move(inFenceDup);

        return true;
    }

    monitor.clearActiveOverlay(true);
    return false;
}
#endif

void CMonitor::updateScanoutFeedbackCandidate(const SP<CWLSurfaceResource>& surface) {
    if (!surface) {
        noteScanoutFeedbackMiss();
        return;
    }

    const auto currentCandidate = m_scanoutCandidateSurface.lock();
    if (currentCandidate == surface) {
        m_scanoutMissFrames = 0;
        if (m_scanoutCandidateFrames < SCANOUT_FEEDBACK_DEBOUNCE_FRAMES)
            ++m_scanoutCandidateFrames;
    } else {
        if (const auto prevFeedback = m_scanoutFeedbackSurface.lock(); prevFeedback && prevFeedback != surface && Render::renderer())
            Render::renderer()->setSurfaceScanoutMode(prevFeedback, nullptr);
        m_scanoutFeedbackSurface.reset();
        m_scanoutCandidateSurface = surface;
        m_scanoutCandidateFrames  = 1;
        m_scanoutMissFrames       = 0;
    }

    if (m_scanoutCandidateFrames >= SCANOUT_FEEDBACK_DEBOUNCE_FRAMES && m_scanoutFeedbackSurface.lock() != surface && Render::renderer()) {
        Render::renderer()->setSurfaceScanoutMode(surface, m_self.lock());
        m_scanoutFeedbackSurface = surface;
    }
}

void CMonitor::noteScanoutFeedbackMiss() {
    if (m_scanoutCandidateSurface.expired() && m_scanoutFeedbackSurface.expired()) {
        m_scanoutCandidateFrames = 0;
        m_scanoutMissFrames      = 0;
        return;
    }

    ++m_scanoutMissFrames;
    if (m_scanoutMissFrames >= SCANOUT_FEEDBACK_DEBOUNCE_FRAMES)
        resetScanoutFeedback();
}

void CMonitor::resetScanoutFeedback() {
    if (const auto feedbackSurf = m_scanoutFeedbackSurface.lock(); feedbackSurf && Render::renderer())
        Render::renderer()->setSurfaceScanoutMode(feedbackSurf, nullptr);

    m_scanoutFeedbackSurface.reset();
    m_scanoutCandidateSurface.reset();
    m_scanoutCandidateFrames = 0;
    m_scanoutMissFrames      = 0;
}

void CMonitor::setPipelinedScanoutSurface(const SP<CWLSurfaceResource>& surface) {
    const auto prev = m_pipelinedScanoutSurface.lock();
    if (prev == surface) {
        if (surface && !surface->isDirectScanoutPipelined())
            surface->setDirectScanoutPipelined(true);
        return;
    }

    if (prev)
        prev->setDirectScanoutPipelined(false);

    m_pipelinedScanoutSurface = surface;
    if (surface)
        surface->setDirectScanoutPipelined(true);
}

bool CMonitor::attemptDirectScanout() {
    static const auto PSAME     = CConfigValue<Config::BOOL>("debug:ds_handle_same_buffer");
    static const auto PSAMEFIFO = CConfigValue<Config::BOOL>("debug:ds_handle_same_buffer_fifo");

    const auto        blockedReason = isDSBlocked();
    if (blockedReason) {
        setPipelinedScanoutSurface(nullptr);
        noteScanoutFeedbackMiss();
        return false;
    }

    const auto PCANDIDATE = m_solitaryClient.lock();
    const auto PSURFACE   = PCANDIDATE->getSolitaryResource();
    auto       PBUFFER    = PSURFACE->m_current.buffer.m_buffer;

#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
    clearActiveOverlay(false);
#endif

#ifdef AQUAMARINE_HAS_PLANE_BOXES
    const auto planeBoxes = computeScanoutBoxesForSurface(PCANDIDATE, PSURFACE);
    if (!planeBoxes) {
        setPipelinedScanoutSurface(nullptr);
        return false;
    }
    const CBox roundedSrc = planeBoxes->srcBox.copy().round();
    const CBox roundedDst = planeBoxes->dstBox.copy().round();

    const auto prevPrimarySrc = m_output->state->primarySrcBox();
    const auto prevPrimaryDst = m_output->state->primaryDstBox();
    const bool primaryBoxChanged =
        planeBoxes->custom ? (!prevPrimarySrc || !prevPrimaryDst || *prevPrimarySrc != planeBoxes->srcBox || *prevPrimaryDst != planeBoxes->dstBox) :
                             (prevPrimarySrc.has_value() || prevPrimaryDst.has_value());
#else
    const CBox roundedSrc{};
    const CBox roundedDst{};
    const bool primaryBoxChanged = false;
#endif

    const bool singleOutputSurface = PSURFACE->m_enteredOutputs.empty() || (PSURFACE->m_enteredOutputs.size() == 1 && PSURFACE->m_enteredOutputs[0] == m_self);
    const bool multiGpu            = isMultiGPU();
    const bool canPipelineScanout  = m_output && m_output->supportsExplicit && !multiGpu && m_mirrors.empty() && !isMirror() &&
        (!Screenshare::mgr() || !Screenshare::mgr()->isOutputBeingCaptured(m_self.lock())) && singleOutputSurface;

    updateScanoutFeedbackCandidate(PSURFACE);

    // #TODO this entire bit needs figuring out, vrr goes down the drain without it
    if (PBUFFER == m_output->state->state().buffer && *PSAME && !primaryBoxChanged) {
        const bool CURSORUPDATED = m_scanoutNeedsCursorUpdate;
        if (m_scanoutNeedsCursorUpdate) {
            if (!m_output->test()) {
                LOG(Log::TRACE, "attemptDirectScanout: failed basic test on cursor update");
                setPipelinedScanoutSurface(nullptr);
                return false;
            }

            PSURFACE->presentFeedback(Time::steadyNow(), m_self.lock());
            PROTO::presentation->tagQueued(m_self.lock(), 0, m_tearingState.activelyTearing, m_vrrActive);

            if (!m_output->commit()) {
                LOG(Log::TRACE, "attemptDirectScanout: failed to commit cursor update");
                PROTO::presentation->discardQueued(m_self.lock(), 0);
                m_lastScanout.reset();
                setPipelinedScanoutSurface(nullptr);
                return false;
            }

            m_scanoutNeedsCursorUpdate = false;
        } else {
            PSURFACE->presentFeedback(Time::steadyNow(), m_self.lock(), true);
        }

        //#TODO this entire bit is bootleg deluxe, above bit is to not make vrr go down the drain, returning early here means fifo gets forever locked.
        if (PSURFACE->m_fifo && !m_tearingState.activelyTearing && *PSAMEFIFO)
            PSURFACE->m_stateQueue.unlockFirst(LOCK_REASON_FIFO);

        setPipelinedScanoutSurface(canPipelineScanout ? PSURFACE : nullptr);

        // unchanged buffer, only serve captures if the cursor moved or it's their first frame
        if (Screenshare::mgr())
            Screenshare::mgr()->onOutputCommit(m_self.lock(), false, CURSORUPDATED);

        return true;
    }

    const auto params = PSURFACE->m_current.buffer->dmabuf();

    if (m_failedScanout && m_failedScanout->matches(PSURFACE, params.format, params.modifier, params.size, m_tearingState.activelyTearing, roundedSrc, roundedDst)) {
        setPipelinedScanoutSurface(nullptr);
        return false;
    }

    const auto renderFormats = m_output ? m_output->getRenderFormats() : std::vector<Aquamarine::SDRMFormat>{};
    if (!renderFormats.empty() && !isScanoutFormatModifierSupported(renderFormats, params.format, params.modifier)) {
        LOG(Log::TRACE, "attemptDirectScanout: skipping unsupported format {} with modifier {}", NFormatUtils::drmFormatToString(params.format),
            NFormatUtils::drmModifierName(params.modifier));
        m_failedScanout = SFailedScanoutKey{
            .surface  = PSURFACE,
            .format   = params.format,
            .modifier = params.modifier,
            .size     = params.size,
            .srcBox   = roundedSrc,
            .dstBox   = roundedDst,
            .tearing  = m_tearingState.activelyTearing,
        };
        setPipelinedScanoutSurface(nullptr);
        return false;
    }

    // Never hand an unsignaled pipelined buffer to KMS when explicit IN_FENCE_FD is unavailable or on multi-GPU.
    if ((multiGpu || !m_output || !m_output->supportsExplicit) && PSURFACE->m_current.scanoutInFence.isValid() && !PSURFACE->m_current.scanoutInFence.isReadable()) {
        setPipelinedScanoutSurface(nullptr);
        return false;
    }

    LOG(Log::TRACE, "attemptDirectScanout: surface {:x} passed, will attempt, buffer {} fmt: {} -> {} (mod {})", rc<uintptr_t>(PSURFACE.get()),
        rc<uintptr_t>(PSURFACE->m_current.buffer.m_buffer.get()), NFormatUtils::drmFormatToString(m_drmFormat), NFormatUtils::drmFormatToString(params.format),
        NFormatUtils::drmModifierName(params.modifier));

    // entering into scanout, so save monitor format
    if (m_lastScanout.expired())
        m_prevDrmFormat = m_drmFormat;

    const auto  previousFormat           = m_drmFormat;
    const auto  previousBuffer           = m_output->state->state().buffer;
    const auto  previousPresentationMode = m_output->state->state().presentationMode;
    bool        scanoutCommitted         = false;
    CScopeGuard rollbackState            = {[this, previousFormat, previousBuffer, previousPresentationMode,
#ifdef AQUAMARINE_HAS_PLANE_BOXES
                                             prevPrimarySrc, prevPrimaryDst,
#endif
                                             &scanoutCommitted]() {
        if (scanoutCommitted)
            return;

        m_drmFormat = previousFormat;
        m_output->state->setFormat(previousFormat);
        m_output->state->setBuffer(previousBuffer);
        m_output->state->setPresentationMode(previousPresentationMode);
#ifdef AQUAMARINE_HAS_PLANE_BOXES
        if (prevPrimarySrc.has_value() && prevPrimaryDst.has_value())
            m_output->state->setPrimaryBox(*prevPrimarySrc, *prevPrimaryDst);
        else
            m_output->state->clearPrimaryBox();
#endif
        m_output->state->resetExplicitFences();
    }};

    const bool  NEEDS_TEST = !m_lastScanout || m_drmFormat != params.format || primaryBoxChanged; // retest on entry, format change, or plane box change
    if (m_drmFormat != params.format) {
        m_output->state->setFormat(params.format);
        m_drmFormat = params.format;
    }

    m_output->state->setBuffer(PBUFFER);
#ifdef AQUAMARINE_HAS_PLANE_BOXES
    if (planeBoxes->custom)
        m_output->state->setPrimaryBox(planeBoxes->srcBox, planeBoxes->dstBox);
    else
        m_output->state->clearPrimaryBox();
#endif
    LOG(Log::TRACE, "attemptDirectScanout: setting presentation mode");
    m_output->state->setPresentationMode(m_tearingState.activelyTearing ? Aquamarine::eOutputPresentationMode::AQ_OUTPUT_PRESENTATION_IMMEDIATE :
                                                                          Aquamarine::eOutputPresentationMode::AQ_OUTPUT_PRESENTATION_VSYNC);

    if (NEEDS_TEST && !m_output->test()) {
        LOG(Log::TRACE, "attemptDirectScanout: failed basic test");
        m_failedScanout = SFailedScanoutKey{
            .surface  = PSURFACE,
            .format   = params.format,
            .modifier = params.modifier,
            .size     = params.size,
            .srcBox   = roundedSrc,
            .dstBox   = roundedDst,
            .tearing  = m_tearingState.activelyTearing,
        };
        setPipelinedScanoutSurface(nullptr);
        return false;
    }

    CFileDescriptor scanoutInFenceDup;
    const bool      needsScanoutInFence = !multiGpu && m_output && m_output->supportsExplicit && PSURFACE->m_current.scanoutInFence.isValid() &&
        !PSURFACE->m_current.scanoutInFence.isReadable();
    if (needsScanoutInFence) {
        scanoutInFenceDup = PSURFACE->m_current.scanoutInFence.duplicate();
        if (!scanoutInFenceDup.isValid()) {
            m_inFence.reset();
            m_output->state->resetExplicitFences();
            setPipelinedScanoutSurface(nullptr);
            return false;
        }
    }

    PSURFACE->presentFeedback(Time::steadyNow(), m_self.lock());

    auto    damageTransaction = m_damage.beginTransaction();
    CRegion scanoutDamage;
#ifdef AQUAMARINE_HAS_PLANE_BOXES
    if (planeBoxes->custom) {
        scanoutDamage = CBox{{}, PSURFACE->m_current.bufferSize};
    } else
#endif
    {
        scanoutDamage = damageTransaction.getBufferDamage(1);
        // the ring is in transformed space, the fb we hand to KMS is in pixel space
        scanoutDamage.transform(Math::wlTransformToHyprutils(Math::invertTransform(m_transform)), m_transformedSize.x, m_transformedSize.y);
        // expand to not miss pixels from rounding, being a bit over is safe, going below is stale pixels.
        scanoutDamage.expand(1).intersect(CBox{{}, m_pixelSize});
    }
    m_output->state->addDamage(scanoutDamage);

    // multigpu needs a fence to trigger fence syncing blits and also committing with the recreated dgpu fence
    if (Render::renderer()->explicitSyncSupported() && multiGpu) {
        auto sync = Render::renderer()->createSyncFDManager();

        if (sync && sync->isValid()) {
            m_inFence = sync->takeFd();
            m_output->state->setExplicitInFence(m_inFence.get());
        } else {
            m_inFence.reset();
            m_output->state->resetExplicitFences(); // good luck.
        }
    } else if (needsScanoutInFence) {
        m_inFence = std::move(scanoutInFenceDup);
#ifdef SYNC_IOC_SET_DEADLINE
        if (m_refreshRate > 0.F) {
            const auto        now        = Time::steadyNow();
            const auto        target     = (m_frameScheduler && m_frameScheduler->targetVBlank().has_value()) ? *m_frameScheduler->targetVBlank() : predictNextPresentTime(now);
            const auto        interval   = refreshInterval();
            const auto        lead       = std::clamp(interval / 4, std::chrono::nanoseconds(1'500'000), std::chrono::nanoseconds(3'500'000));
            const auto        deadline   = std::max(now, target - lead);
            const int64_t     deadlineNs = std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::nanoseconds>(deadline.time_since_epoch()).count());
            sync_set_deadline args{.deadline_ns = sc<uint64_t>(deadlineNs), .pad = 0};
            ioctl(m_inFence.get(), SYNC_IOC_SET_DEADLINE, &args);
        }
#endif
        m_output->state->setExplicitInFence(m_inFence.get());
    } else {
        m_inFence.reset();
        m_output->state->resetExplicitFences();
    }

    COutputCommitCoordinator::SFrame frame{
        .kind              = COutputCommitCoordinator::FRAME_DIRECT_SCANOUT,
        .damage            = std::move(damageTransaction),
        .scanoutCandidate  = PCANDIDATE,
        .rollbackSwapchain = false,
        .tearing           = m_tearingState.activelyTearing,
        .vrr               = m_vrrActive,
        .previousFormat    = previousFormat,
    };

    const auto result = m_commitCoordinator->submit(std::move(frame));
    if (result == COutputCommitCoordinator::SUBMIT_FAILED) {
        LOG(Log::TRACE, "attemptDirectScanout: failed to scanout surface");
        m_lastScanout.reset();
        m_failedScanout = SFailedScanoutKey{
            .surface  = PSURFACE,
            .format   = params.format,
            .modifier = params.modifier,
            .size     = params.size,
            .srcBox   = roundedSrc,
            .dstBox   = roundedDst,
            .tearing  = m_tearingState.activelyTearing,
        };
        setPipelinedScanoutSurface(nullptr);
        return false;
    }

    m_failedScanout.reset();
    scanoutCommitted = true;
    setPipelinedScanoutSurface(canPipelineScanout ? PSURFACE : nullptr);

    if (m_tearingState.activelyTearing)
        m_tearingState.busy = true;

    m_scanoutNeedsCursorUpdate = false;

    if (!PBUFFER->lockedByBackend || PBUFFER->m_hlEvents.backendRelease)
        return true;

    // lock buffer while DRM/KMS is using it, then release it when page flip happens since DRM/KMS should be done by then
    // btw buffer's syncReleaser will take care of signaling release point, so we don't do that here
    PBUFFER->lock();
    PBUFFER->onBackendRelease([wb = WP<IHLBuffer>{PBUFFER}] {
        if (wb)
            wb->unlock();
    });

    return true;
}

void CMonitor::handleDSleave() {
    LOG(Log::DEBUG, "Left a direct scanout.");
    setPipelinedScanoutSurface(nullptr);
    m_lastScanout.reset();
    m_failedScanout.reset();
    m_previousFSWindow.reset(); // recalc fs settings
    m_directScanoutIsActive = false;

    // reset DRM format, but only if needed since it might modeset
    if (m_output && m_output->state->state().drmFormat != m_prevDrmFormat)
        m_output->state->setFormat(m_prevDrmFormat);

#ifdef AQUAMARINE_HAS_PLANE_BOXES
    if (m_output && m_output->state)
        m_output->state->clearPrimaryBox();
#endif

    m_drmFormat   = m_prevDrmFormat;
    m_blurFBDirty = true;
    m_damage.damageEntire();

    // if swapchain in DS is an 8-bit format whilst we are configured for 10-bit, we may see a visible flicker
    // when leaving DS. Update the swapchain format here before any further rendering to avoid that
    m_state.updateSwapchain();
}

bool CMonitor::canAttemptDirectScanoutFast() const {
    return !m_solitaryClient.expired() || !m_lastScanout.expired() || m_directScanoutIsActive;
}

bool CMonitor::isMultiGPU() {
    if (!m_output || !Core::compositor())
        return false;

    const auto BACKEND = m_output->getBackend();
    if (!BACKEND)
        return false;

    const auto PREFERREDALLOCATOR = BACKEND->preferredAllocator();
    const int  allocatorFD        = PREFERREDALLOCATOR ? PREFERREDALLOCATOR->drmFD() : -1;
    const int  compositorFD       = Core::compositor()->m_drm.fd;

    if (allocatorFD < 0 || compositorFD < 0) {
        m_cachedAllocatorDRMDev.reset();
        m_cachedCompositorDRMDev.reset();
        m_cachedAllocatorDRMFD  = allocatorFD;
        m_cachedCompositorDRMFD = compositorFD;
        m_cachedSameGPU         = true;
        return false;
    }

    const auto allocatorDev  = DRM::devIDFromFD(allocatorFD);
    const auto compositorDev = DRM::devIDFromFD(compositorFD);

    // AQ can reopen DRM nodes for refcounting, so raw fd numbers are not a stable cache key.
    const bool useDeviceIDCache = allocatorDev.has_value() && compositorDev.has_value();
    const bool cacheStale       = !m_cachedSameGPU ||
        (useDeviceIDCache ? m_cachedAllocatorDRMDev != allocatorDev || m_cachedCompositorDRMDev != compositorDev :
                            m_cachedAllocatorDRMFD != allocatorFD || m_cachedCompositorDRMFD != compositorFD);

    if (cacheStale) {
        m_cachedAllocatorDRMDev  = allocatorDev;
        m_cachedCompositorDRMDev = compositorDev;
        m_cachedAllocatorDRMFD   = allocatorFD;
        m_cachedCompositorDRMFD  = compositorFD;
        m_cachedSameGPU          = DRM::sameGpu(allocatorFD, compositorFD);
    }

    return !*m_cachedSameGPU;
}

bool CMonitor::shouldUseSoftwareCursors() {
    static auto PNOHW      = CConfigValue<Config::INTEGER>("cursor:no_hardware_cursors");
    static auto PINVISIBLE = CConfigValue<Config::BOOL>("cursor:invisible");

    if (m_tearingState.activelyTearing)
        return true;

    if (*PINVISIBLE != 0)
        return true;

    switch (*PNOHW) {
        case 0: return false;
        case 1: return true;
        case 2: return Render::renderer()->isNvidia() && (Render::renderer()->isMgpu() || State::monitorLayoutController()->isVRRActiveOnAnyMonitor());
        default: break;
    }

    return true;
}

void CMonitor::setDPMS(bool on) {
    // Don't trigger animation if the target state is the same
    if (m_dpmsStatus == on)
        return;

    clearDpmsRetry();

    m_dpmsStatus = on;
    m_events.dpmsChanged.emit();

    if (on) {
        // enable the monitor. Wait for the frame to be presented, then begin animation
        m_dpmsBlackOpacity->setCallbackOnEnd(nullptr);
        m_dpmsBlackOpacity->setValueAndWarp(1.F);
        m_pendingDpmsAnimation        = true;
        m_pendingDpmsAnimationCounter = 0;
        commitDPMSState(true);
    } else {
#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
        clearActiveOverlay(false);
#endif
        // disable the monitor. Begin the animation, then do dpms on its end.
        m_dpmsBlackOpacity->setCallbackOnEnd(nullptr);
        m_dpmsBlackOpacity->setValueAndWarp(0.F);
        *m_dpmsBlackOpacity = 1.F;
        m_dpmsBlackOpacity->setCallbackOnEnd(
            [this, self = m_self](auto) {
                if (!self)
                    return;

                // commit DPMS to disable the monitor, it's fully black now
                commitDPMSState(false);
            },
            true);
    }
}

void CMonitor::clearDpmsRetry() {
    if (!m_dpmsRetryTimer)
        return;

    m_dpmsRetryTimer->cancel();
    if (EventLoop::mgr())
        EventLoop::mgr()->removeTimer(m_dpmsRetryTimer);
    m_dpmsRetryTimer.reset();
}

void CMonitor::commitDPMSState(bool state) {
    clearDpmsRetry();

#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
    if (!state)
        clearActiveOverlay(false);
#endif

    m_output->state->resetExplicitFences();
    m_output->state->setEnabled(state);

    if (!m_state.commit()) {
        LOG(Log::ERR, "Couldn't commit output {} for DPMS = {}, will retry.", m_name, state);

        // retry in 2 frames. This could happen when the DRM backend rejects our commit
        // because disable + enable were sent almost instantly

        m_dpmsRetryTimer = makeShared<EventLoop::CEventLoopTimer>(
            std::chrono::milliseconds(2000 / std::max(1, sc<int>(m_refreshRate))),
            [this, self = m_self](SP<EventLoop::CEventLoopTimer> s, void* d) {
                if (!self)
                    return;

                clearDpmsRetry();

                m_output->state->resetExplicitFences();
                m_output->state->setEnabled(m_dpmsStatus);

                if (!m_state.commit()) {
                    LOG(Log::ERR, "Couldn't retry committing output {} for DPMS = {}", m_name, m_dpmsStatus);
                    return;
                }
            },
            nullptr);
        EventLoop::mgr()->addTimer(m_dpmsRetryTimer);

        return;
    }

    if (state)
        Render::renderer()->damageMonitor(m_self.lock());
    else {
        if (Render::renderer())
            Render::renderer()->trimIdleVram(m_self.lock(), true);
        if (m_resources)
            m_resources->trimForDPMSOff();
    }
}

void CMonitor::debugLastPresentation(const std::string& message) {
    LOG(Log::TRACE, "{} (last presentation {} - {} fps)", message, m_lastPresentationTimer.getMillis(),
        m_lastPresentationTimer.getMillis() > 0 ? 1000.0f / m_lastPresentationTimer.getMillis() : 0.0f);
}

void CMonitor::onCursorMovedOnMonitor() {
    if (!m_tearingState.activelyTearing || !m_solitaryClient || !Render::renderer()->shouldRenderCursor())
        return;

    // submit a frame immediately. This will only update the cursor pos.
    // output->state->setBuffer(output->state->state().buffer);
    // output->state->addDamage(CRegion{});
    // output->state->setPresentationMode(Aquamarine::eOutputPresentationMode::AQ_OUTPUT_PRESENTATION_IMMEDIATE);
    // if (!output->commit())
    //     LOG(Log::ERR, "onCursorMovedOnMonitor: tearing and wanted to update cursor, failed.");

    // FIXME: try to do the above. We currently can't just render because drm is a fucking bitch
    // and throws a "nO pRoP cAn Be ChAnGeD dUrInG AsYnC fLiP" on crtc_x
    // this will throw too but fix it if we use sw cursors

    m_tearingState.frameScheduledWhileBusy = true;
}

bool CMonitor::supportsWideColor() {
    switch (m_supportsWideColor) {
        case -1: return false;
        case 1: return true;
        default: return m_output->parsedEDID.supportsBT2020;
    }
}

bool CMonitor::supportsHDR() {
    if (!supportsWideColor())
        return false;

    switch (m_supportsHDR) {
        case -1: return false;
        case 1: return true;
        default: return m_output->parsedEDID.hdrMetadata.has_value() ? m_output->parsedEDID.hdrMetadata->supportsPQ : false;
    }
}

float CMonitor::minLuminance(float defaultValue) {
    return m_minLuminance >= 0 ? m_minLuminance : (m_output->parsedEDID.hdrMetadata.has_value() ? m_output->parsedEDID.hdrMetadata->desiredContentMinLuminance : defaultValue);
}

int CMonitor::maxLuminance(int defaultValue) {
    return m_maxLuminance >= 0 ? m_maxLuminance : (m_output->parsedEDID.hdrMetadata.has_value() ? m_output->parsedEDID.hdrMetadata->desiredContentMaxLuminance : defaultValue);
}

int CMonitor::maxAvgLuminance(int defaultValue) {
    return m_maxAvgLuminance >= 0 ? m_maxAvgLuminance :
                                    (m_output->parsedEDID.hdrMetadata.has_value() ? m_output->parsedEDID.hdrMetadata->desiredMaxFrameAverageLuminance : defaultValue);
}

float CMonitor::maxFALL() {
    return m_maxAvgLuminance >= 0 ? m_maxAvgLuminance : (m_output->parsedEDID.hdrMetadata.has_value() ? m_output->parsedEDID.hdrMetadata->desiredMaxFrameAverageLuminance : 0);
}

float CMonitor::maxCLL() {
    return m_maxLuminance >= 0 ? m_maxLuminance : (m_output->parsedEDID.hdrMetadata.has_value() ? m_output->parsedEDID.hdrMetadata->desiredContentMaxLuminance : 0);
}

bool CMonitor::wantsWideColor() {
    const auto& DESC = m_imageDescription->value();
    return supportsWideColor() && (wantsHDR() || (DESC.primariesNameSet && DESC.primariesNamed == CM_PRIMARIES_BT2020));
}

bool CMonitor::wantsHDR() {
    return supportsHDR() && inHDR();
}

bool CMonitor::inHDR() {
    return m_output->state->state().hdrMetadata.hdmi_metadata_type1.eotf == 2;
}

std::optional<NColorManagement::PImageDescription> CMonitor::getFSImageDescription() {

    const auto FS_WINDOW = Fullscreen::controller()->getFullscreenWindow(m_self.lock());
    const auto ROOT_SURF = FS_WINDOW ? FS_WINDOW->wlSurface()->resource() : nullptr;

    if (!ROOT_SURF)
        return {};

    const auto SURF = ROOT_SURF->findWithCM();
    return SURF ? SURF->m_colorManagement->imageDescriptionPtr() : getDefaultImageDescription();
}

// the HDR description auto HDR would switch to, offered to the fullscreen surface so it can trigger the switch
std::optional<NColorManagement::PImageDescription> CMonitor::getAutoHDRImageDescription(const SP<CWLSurfaceResource>& surface) {
    const auto FS_WINDOW = Fullscreen::controller()->getFullscreenWindow(m_self.lock());
    if (!FS_WINDOW || FS_WINDOW->wlSurface()->resource() != surface || !prefersHDRFor(FS_WINDOW))
        return {};

    return getHDRImageDescription(getAutoHDRType());
}

// true when cm_auto_hdr is prefer_hdr or prefer_hdredid and the auto HDR description may be the window's preferred one. window is this monitor's fullscreen window
bool CMonitor::prefersHDRFor(PHLWINDOW window) {
    static const auto PAUTOHDR = CConfigValue<Config::INTEGER>("render:cm_auto_hdr");

    if (!window || *PAUTOHDR < 3 || !supportsHDR() || !m_activeMonitorRule.m_iccFile.empty() || m_cmType == NCMType::CM_HDR || m_cmType == NCMType::CM_HDR_EDID)
        return false;

    return !window->m_ruleApplicator->noAutoHDR().valueOrDefault();
}

// CM type auto HDR switches to, EDID primaries for hdredid and prefer_hdredid
NCMType::eCMType CMonitor::getAutoHDRType() {
    static const auto PAUTOHDR = CConfigValue<Config::INTEGER>("render:cm_auto_hdr");

    return *PAUTOHDR == 2 || *PAUTOHDR == 4 ? NCMType::CM_HDR_EDID : NCMType::CM_HDR;
}

NColorManagement::SPCPRimaries CMonitor::getMasteringPrimaries() {
    return m_output->parsedEDID.chromaticityCoords.has_value() ?
        NColorManagement::SPCPRimaries{
            .red   = {.x = m_output->parsedEDID.chromaticityCoords->red.x, .y = m_output->parsedEDID.chromaticityCoords->red.y},
            .green = {.x = m_output->parsedEDID.chromaticityCoords->green.x, .y = m_output->parsedEDID.chromaticityCoords->green.y},
            .blue  = {.x = m_output->parsedEDID.chromaticityCoords->blue.x, .y = m_output->parsedEDID.chromaticityCoords->blue.y},
            .white = {.x = m_output->parsedEDID.chromaticityCoords->white.x, .y = m_output->parsedEDID.chromaticityCoords->white.y},
        } :
        NColorManagement::SPCPRimaries{};
}

NColorManagement::SImageDescription::SPCMasteringLuminances CMonitor::getMasteringLuminances() {
    return {
        .min = m_minLuminance >= 0 ? m_minLuminance : (m_output->parsedEDID.hdrMetadata.has_value() ? m_output->parsedEDID.hdrMetadata->desiredContentMinLuminance : 0),
        .max = m_maxLuminance >= 0 ? m_maxLuminance : (m_output->parsedEDID.hdrMetadata.has_value() ? m_output->parsedEDID.hdrMetadata->desiredContentMaxLuminance : 0),
    };
}

NColorManagement::PImageDescription CMonitor::getHDRImageDescription(NCMType::eCMType cmType) {
    const auto  masteringPrimaries = getMasteringPrimaries();
    const auto& defaultHDR         = DEFAULT_HDR_IMAGE_DESCRIPTION->value();
    const bool  edidPrimaries      = cmType == NCMType::CM_HDR_EDID;
    const auto  primaries =
        edidPrimaries && m_output->parsedEDID.chromaticityCoords.has_value() ? masteringPrimaries : NColorManagement::getPrimaries(NColorManagement::CM_PRIMARIES_BT2020);

    return CImageDescription::from({
        .transferFunction    = NColorManagement::CM_TRANSFER_FUNCTION_ST2084_PQ,
        .primariesNameSet    = !edidPrimaries,
        .primariesNamed      = NColorManagement::CM_PRIMARIES_BT2020,
        .primaries           = primaries,
        .masteringPrimaries  = masteringPrimaries,
        .luminances          = {.min       = minLuminance() >= 0 ? minLuminance() : defaultHDR.getTFMinLuminance(),
                                .max       = maxLuminance() > 0 ? sc<uint32_t>(maxLuminance()) : sc<uint32_t>(defaultHDR.getTFMaxLuminance()),
                                .reference = sc<uint32_t>(defaultHDR.getTFRefLuminance())},
        .masteringLuminances = getMasteringLuminances(),
        .maxCLL              = maxCLL(),
        .maxFALL             = maxFALL(),
    });
}

uint32_t CMonitor::getPreferredReadFormat() {
    static const auto PFORCE8BIT = CConfigValue<Config::BOOL>("misc:screencopy_force_8b");

    // captures are rendered, not copied from the scanned out client buffer, so read in the monitor's own format
    auto monFmt = m_directScanoutIsActive && m_prevDrmFormat != DRM_FORMAT_INVALID ? m_prevDrmFormat : m_output->state->state().drmFormat;

    if (*PFORCE8BIT)
        if (monFmt == DRM_FORMAT_BGRA1010102 || monFmt == DRM_FORMAT_ARGB2101010 || monFmt == DRM_FORMAT_XRGB2101010 || monFmt == DRM_FORMAT_BGRX1010102 ||
            monFmt == DRM_FORMAT_XBGR2101010)
            monFmt = DRM_FORMAT_XRGB8888;

    return monFmt;
}

bool CMonitor::needsCM() {
    const auto SRC_DESC = getFSImageDescription();
    return SRC_DESC.has_value() && SRC_DESC.value() != m_imageDescription;
}

static bool isCompatibleTF(eTransferFunction sourceTF, eTransferFunction targetTF) {
    static auto PNONSHADER = CConfigValue<Config::INTEGER>("render:non_shader_cm");
    const auto  sdrEOTF    = NTransferFunction::fromConfig();
    return sourceTF == targetTF                                                                                                         // same
        || (sdrEOTF == NTransferFunction::TF_FORCED_GAMMA22 && sourceTF == NColorManagement::CM_TRANSFER_FUNCTION_SRGB                  // forced source gamma22 to output gamma22
            && targetTF == NColorManagement::CM_TRANSFER_FUNCTION_GAMMA22)                                                              //
        || (*PNONSHADER == CM_NS_ONDEMAND                                                                                               // FIXME incorrect but good enough for DS
            && (sourceTF == NColorManagement::CM_TRANSFER_FUNCTION_GAMMA22 || sourceTF == NColorManagement::CM_TRANSFER_FUNCTION_SRGB)  //
            && (targetTF == NColorManagement::CM_TRANSFER_FUNCTION_GAMMA22 || targetTF == NColorManagement::CM_TRANSFER_FUNCTION_SRGB)) //
        ;
}

// TODO support more drm properties
bool CMonitor::canNoShaderCM(bool forDSmode) {
    static auto PNONSHADER = CConfigValue<Config::INTEGER>("render:non_shader_cm");
    if (*PNONSHADER == CM_NS_DISABLE)
        return false;

    const auto SRC_DESC = getFSImageDescription();
    if (!SRC_DESC.has_value())
        return false;

    const auto& DST_DESC = forDSmode ? m_imageDescription : resources()->m_imageDescription;
    if (SRC_DESC.value() == DST_DESC)
        return true; // no CM needed

    const auto& SRC_DESC_VALUE = SRC_DESC.value()->value();

    if (m_imageDescription->value().icc.present)
        return false;

    LOG(Log::TRACE, "CM: can no shder compares src={} to output={}", SRC_DESC_VALUE, m_imageDescription->value());

    const auto& DST_VALUE  = DST_DESC->value();
    const bool  IS_SDR     = SRC_DESC_VALUE.transferFunction == CM_TRANSFER_FUNCTION_SRGB || SRC_DESC_VALUE.transferFunction == CM_TRANSFER_FUNCTION_GAMMA22;
    const bool  SAME_RANGE = IS_SDR ? luminanceNear(mapBlackAndRefWhite(SRC_DESC_VALUE.getTFMinLuminance(), SRC_DESC_VALUE.getTFMaxLuminance(), SRC_DESC_VALUE.getTFRefLuminance(),
                                                                        DST_VALUE.getTFMinLuminance(), DST_VALUE.luminances.reference),
                                                    DST_VALUE.getTFMaxLuminance()) :
                                      SRC_DESC_VALUE.getTFMinLuminance() == DST_VALUE.getTFMinLuminance() && SRC_DESC_VALUE.getTFMaxLuminance() == DST_VALUE.getTFMaxLuminance();

    // only primaries differ
    return (
        isCompatibleTF(SRC_DESC_VALUE.transferFunction, DST_DESC->value().transferFunction) //
        && SRC_DESC_VALUE.transferFunctionPower == DST_DESC->value().transferFunctionPower  //
        && SAME_RANGE                                                                       //
        && (!inHDR() || SRC_DESC_VALUE.luminances == DST_DESC->value().luminances)
        // not used by shaders atm
        // && SRC_DESC_VALUE.masteringLuminances == m_imageDescription->value().masteringLuminances && SRC_DESC_VALUE.maxCLL == m_imageDescription->value().maxCLL && SRC_DESC_VALUE.maxFALL == m_imageDescription->value().maxFALL
    );
}

bool CMonitor::doesNoShaderCM() {
    return m_noShaderCTM || m_desktopNoShaderCTM;
}

bool CMonitor::canDesktopNoShaderCTM() {
    static auto PNONSHADER = CConfigValue<Config::INTEGER>("render:non_shader_cm");
    if (*PNONSHADER == CM_NS_DISABLE || *PNONSHADER == CM_NS_IGNORE)
        return false;

    if (inHDR() || !m_output || !m_output->getBackend() || m_output->getBackend()->type() != Aquamarine::AQ_BACKEND_DRM)
        return false;

    const auto& SRC_DESC = workBufferImageDescription()->value();
    const auto& DST_DESC = m_imageDescription->value();
    if (SRC_DESC == DST_DESC || DST_DESC.icc.present)
        return false;

    return isCompatibleTF(SRC_DESC.transferFunction, DST_DESC.transferFunction) && SRC_DESC.transferFunctionPower == DST_DESC.transferFunctionPower &&
        SRC_DESC.getTFMinLuminance() == DST_DESC.getTFMinLuminance() && SRC_DESC.getTFMaxLuminance() == DST_DESC.getTFMaxLuminance();
}

static std::vector<uint16_t> resampleInterleavedToKms(const SVCGTTable16& t, size_t gammaSize) {
    const size_t entries = sc<size_t>(t.entries);

    if (gammaSize == 0 || entries == 0)
        return {};

    if (t.ch[0].size() < entries || t.ch[1].size() < entries || t.ch[2].size() < entries)
        return {};

    std::vector<uint16_t> out(gammaSize * 3);

    // No resampling is needed when the VCGT already matches the KMS LUT size.
    if (gammaSize == entries) {
        const uint16_t* __restrict red   = t.ch[0].data();
        const uint16_t* __restrict green = t.ch[1].data();
        const uint16_t* __restrict blue  = t.ch[2].data();
        uint16_t* __restrict dst         = out.data();

        for (size_t i = 0; i < gammaSize; ++i) {
            const size_t dstIndex = i * 3;

            dst[dstIndex + 0] = red[i];
            dst[dstIndex + 1] = green[i];
            dst[dstIndex + 2] = blue[i];
        }

        return out;
    }

    auto sample = [&](int c, float x) -> uint16_t {
        const float maxX = t.entries - 1;
        x                = std::clamp(x, 0.F, maxX);

        const size_t i0 = sc<size_t>(std::floor(x));
        const size_t i1 = std::min(i0 + 1, sc<size_t>(t.entries - 1));
        const float  f  = x - sc<float>(i0);

        const float  v0 = sc<float>(t.ch[c][i0]);
        const float  v1 = sc<float>(t.ch[c][i1]);
        const float  v  = v0 + ((v1 - v0) * f);

        int64_t      vi = std::round(v);
        vi              = std::clamp(vi, sc<int64_t>(0), sc<int64_t>(65535));

        return sc<uint16_t>(vi);
    };

    for (size_t i = 0; i < gammaSize; ++i) {
        const float x = sc<float>(i) * sc<float>(t.entries - 1) / sc<float>(gammaSize - 1);

        out[i * 3 + 0] = sample(0, x);
        out[i * 3 + 1] = sample(1, x);
        out[i * 3 + 2] = sample(2, x);
    }

    return out;
}

void CMonitor::updateVCGTRamps() {
    auto gammaSize = m_output->getGammaSize();

    if (gammaSize <= 10) {
        LOG(Log::DEBUG, "CMonitor::updateVCGTRamps: skipping, no gamma ramp for output");
        return;
    }

    if (!m_imageDescription->value().icc.vcgt) {
        if (m_vcgtRampsSet)
            m_output->state->setGammaLut({});

        m_vcgtRampsSet = false;
        return;
    }

    // build table
    auto table = resampleInterleavedToKms(*m_imageDescription->value().icc.vcgt, gammaSize);

    m_output->state->setGammaLut(table);

    m_vcgtRampsSet = true;
}

bool CMonitor::gammaRampsInUse() {
    return m_vcgtRampsSet;
}

CMonitorState::CMonitorState(CMonitor* owner) : m_owner(owner) {
    ;
}

void CMonitorState::ensureBufferPresent() {
    const auto& STATE = m_owner->m_output->state->state();
    if (!STATE.enabled) {
        LOG(Log::TRACE, "CMonitorState::ensureBufferPresent: Ignoring, monitor is not enabled");
        return;
    }

    if (STATE.buffer) {
        if (const auto params = STATE.buffer->dmabuf(); params.success && params.format == m_owner->m_drmFormat)
            return;
    }

    // this is required for modesetting being possible and might be missing in case of first tests in the renderer
    // where we test modes and buffers
    LOG(Log::DEBUG, "CMonitorState::ensureBufferPresent: no buffer or mismatched format, attaching one from the swapchain for modeset being possible");
    m_owner->m_output->state->setBuffer(m_owner->m_output->swapchain->next(nullptr));
    m_owner->m_output->swapchain->rollback(); // restore the counter, don't advance the swapchain
}

bool CMonitorState::commit() {
    if (m_owner->m_deferInitialCommit) {
        if (!updateSwapchain())
            return false;

        LOG(Log::DEBUG, "CMonitorState::commit: deferring initial commit for {} until first rendered frame", m_owner->m_name);
        return true;
    }

    if (m_owner->m_commitCoordinator->deferStateCommit())
        return true;

    if (!updateSwapchain())
        return false;

    Event::bus()->m_events.monitor.preCommit.emit(m_owner->m_self.lock());

    ensureBufferPresent();

    bool ret = m_owner->m_output->commit();
    return ret;
}

bool CMonitorState::test() {
    if (!updateSwapchain())
        return false;

    ensureBufferPresent();

    return m_owner->m_output->test();
}

bool CMonitorState::updateSwapchain() {
    if (!m_owner->m_output)
        return false;

    const auto& OPTIONS = m_owner->m_output->swapchain->currentOptions();
    const auto& STATE   = m_owner->m_output->state->state();
    const auto& MODE    = STATE.mode ? STATE.mode : STATE.customMode;
    if (!MODE) {
        LOG(Log::WARN, "updateSwapchain: No mode?");
        return true;
    }

    if (OPTIONS.format == m_owner->m_drmFormat && OPTIONS.scanout && OPTIONS.length == 3 && OPTIONS.size == MODE->pixelSize)
        return true;

    auto options    = OPTIONS;
    options.format  = m_owner->m_drmFormat;
    options.scanout = true;
    options.length  = 3;
    options.size    = MODE->pixelSize;
    return m_owner->m_output->swapchain->reconfigure(options);
}
void CMonitorState::applyModeWithSwapchain(const SP<Aquamarine::SOutputMode>& mode) {
    m_owner->m_output->state->setMode(mode);
    updateSwapchain();
}

void CMonitorState::applyCustomModeWithSwapchain(const SP<Aquamarine::SOutputMode>& mode) {
    m_owner->m_output->state->setCustomMode(mode);
    updateSwapchain();
}

bool CMonitor::needsACopyFB() {
    return !m_mirrors.empty() || Screenshare::mgr()->outputNeedsCopyFB(m_self.lock());
}

bool CMonitor::needsUnmodifiedCopy() {
    static const auto PKEEP = CConfigValue<Config::INTEGER>("render:keep_unmodified_copy");
    if (*PKEEP != 2)
        return *PKEEP == 1;

    const bool HAS_MODS = m_sdrMinLuminance != SDR_MIN_LUMINANCE || m_sdrMaxLuminance != SDR_MAX_LUMINANCE || (m_sdrBrightness > 0 && m_sdrBrightness != 1.0) ||
        (m_sdrSaturation > 0 && m_sdrSaturation != 1.0);

    if (!HAS_MODS)
        return false;

    // TODO handle some FP16 cases
    return m_imageDescription->value().transferFunction == CM_TRANSFER_FUNCTION_ST2084_PQ || m_imageDescription->value().transferFunction == CM_TRANSFER_FUNCTION_HLG;
}

bool CMonitor::useFP16() {
    static const auto PFP16 = CConfigValue<Config::INTEGER>("render:use_fp16");

    auto              isSRGB = [this] {
        if (m_imageDescription->value().transferFunction != CM_TRANSFER_FUNCTION_SRGB && m_imageDescription->value().transferFunction != CM_TRANSFER_FUNCTION_GAMMA22)
            return false;

        if (m_imageDescription->value().primariesNamed != CM_PRIMARIES_SRGB)
            return false;

        return true;
    };

    // Auto: use FP16 if the monitor is not sRGB or is 10 bit
    return Render::renderer()->fp16Supported() && (*PFP16 == 1 || (*PFP16 == 2 && (!isSRGB() || m_enabled10bit)));
}

PImageDescription CMonitor::workBufferImageDescription() {
    static const auto PFP16TF = CConfigValue<Config::INTEGER>("render:fp16_sdr_tf");

    if (!useFP16() && !m_imageDescription->value().icc.present)
        return m_imageDescription;

    const auto& value = m_imageDescription->value();

    const bool  isHDRLikeTF =
        value.transferFunction == CM_TRANSFER_FUNCTION_ST2084_PQ || value.transferFunction == CM_TRANSFER_FUNCTION_HLG || value.transferFunction == CM_TRANSFER_FUNCTION_EXT_LINEAR;

    const auto& cached = m_cachedInternalDescription->value();

    // HDR
    if (isHDRLikeTF || *PFP16TF != 0) {
        if (cached.transferFunction != LINEAR_IMAGE_DESCRIPTION->value().transferFunction || cached.luminances != value.luminances)
            m_cachedInternalDescription = LINEAR_IMAGE_DESCRIPTION->with(value.luminances);
        return m_cachedInternalDescription;
    }

    // SDR
    if (cached.transferFunction != chooseTF(m_sdrEotf))
        m_cachedInternalDescription = CImageDescription::from(SImageDescription{
            .transferFunction = chooseTF(m_sdrEotf),
            .primariesNameSet = true,
            // render:keep_unmodified_copy and other conditions that trigger MRT for screen sharing expect a work buffer with sRGB primaries
            .primariesNamed = NColorManagement::CM_PRIMARIES_SRGB,
            .primaries      = NColorPrimaries::BT709,
        });

    return m_cachedInternalDescription;
}

WP<CMonitorResources> CMonitor::resources() {
    const auto DRM_FORMAT = useFP16() ? DRM_FORMAT_ABGR16161616F : m_output->state->state().drmFormat;
    const auto DESC       = workBufferImageDescription();

    if (!m_resources || m_resources->m_drmFormat != DRM_FORMAT || m_resources->m_size != m_transformedSize)
        m_resources = makeUnique<CMonitorResources>(m_self, DRM_FORMAT, m_transformedSize, DESC);

    if (m_resources->m_imageDescription != DESC)
        m_resources->setImageDescription(DESC);

    return m_resources;
}

bool CMonitor::trySetFormat(std::span<const uint32_t> formats) {
    for (auto fmt : formats) {
        m_output->state->setFormat(fmt);
        m_prevDrmFormat = m_drmFormat;
        m_drmFormat     = fmt;

        const auto fmtName = NFormatUtils::drmFormatToString(fmt);
        if (!m_state.test()) {
            LOG(Log::ERR, "output {} failed basic test on format {}", m_name, fmtName);
        } else {
            LOG(Log::DEBUG, "output {} succeeded basic test on format {}", m_name, fmtName);
            return true;
        }
    }
    return false;
}

std::chrono::nanoseconds CMonitor::refreshInterval() const {
    if (m_refreshInterval.count() > 0)
        return m_refreshInterval;
    const double hz = m_refreshRate > 1.f ? sc<double>(m_refreshRate) : 60.0;
    return std::chrono::nanoseconds(sc<int64_t>(1'000'000'000.0 / hz));
}

void CMonitor::flushDeferredFrameCallbacks(const Time::steady_tp& when) {
    if (m_deferredFrameCallbacks.empty())
        return;

    auto callbacks = std::exchange(m_deferredFrameCallbacks, {});
    for (const auto& cb : callbacks) {
        if (cb)
            cb->send(when);
    }
}

void CMonitor::scheduleNoDamageFrameTimer(std::chrono::nanoseconds delay) {
    if (m_noDamageFrameTimer && m_noDamageFrameTimer->armed())
        return;

    clearNoDamageFrameTimer();

    if (!EventLoop::mgr())
        return;

    m_noDamageFrameTimer = makeShared<EventLoop::CEventLoopTimer>(
        delay,
        [self = m_self](SP<EventLoop::CEventLoopTimer>, void*) {
            const auto mon = self.lock();
            if (!mon)
                return;

            mon->clearNoDamageFrameTimer();

            if (!mon->m_enabled || !mon->m_output || !Core::compositor() || !Core::compositor()->m_sessionActive)
                return;

            if (mon->m_damage.hasChanged() || mon->m_output->pendingPageFlip())
                return;

            const auto now               = Time::steadyNow();
            mon->m_lastNoDamageFrameSent = now;
            if (Render::renderer())
                Render::renderer()->sendFrameEventsToMonitor(mon, now);
            mon->flushDeferredFrameCallbacks(now);
        },
        nullptr);
    EventLoop::mgr()->addTimer(m_noDamageFrameTimer);
}

void CMonitor::clearNoDamageFrameTimer() {
    if (!m_noDamageFrameTimer)
        return;

    m_noDamageFrameTimer->cancel();
    if (EventLoop::mgr())
        EventLoop::mgr()->removeTimer(m_noDamageFrameTimer);
    m_noDamageFrameTimer.reset();
}

Time::steady_tp CMonitor::predictNextPresentTime(Time::steady_tp now) const {
    if (m_vrrActive)
        return now;

    const auto INTERVAL = refreshInterval();
    if (!m_hasPresentTime || (m_lastPresentTime - now) > INTERVAL / 2 || (now - m_lastPresentTime) > INTERVAL * 8)
        return now + INTERVAL;

    const auto ELAPSED   = std::max(now - m_lastPresentTime, std::chrono::nanoseconds(0));
    const auto MARGIN    = std::min(INTERVAL / 4, std::chrono::nanoseconds(1'500'000));
    const auto CYCLES    = (ELAPSED + MARGIN) / INTERVAL + 1 + (m_frameScheduler && m_frameScheduler->isStagingThirdFrame() ? 1 : 0);
    const auto PREDICTED = m_lastPresentTime + CYCLES * INTERVAL;

    return std::clamp(PREDICTED, now, now + INTERVAL * 3);
}
