#include "MonitorFrameScheduler.hpp"
#include "../config/ConfigValue.hpp"
#include "../Compositor.hpp"
#include "../render/Renderer.hpp"
#include "../eventLoop/EventLoopManager.hpp"
#include "../eventLoop/EventLoopTimer.hpp"
#include "OutputCommitCoordinator.hpp"
#include <algorithm>
#include <sys/timerfd.h>
#include <unistd.h>
#include <wayland-server-core.h>

using namespace Render::GL;
using namespace Monitor;

namespace {
    constexpr int                      TRIPLE_BUFFER_HYSTERESIS_FRAMES = 10;
    constexpr std::chrono::nanoseconds MIN_SAFETY_MARGIN{1'500'000};
    constexpr std::chrono::nanoseconds MAX_BASE_SAFETY_MARGIN{2'500'000};
    constexpr std::chrono::nanoseconds MARGIN_MISS_BUMP{1'000'000};
    constexpr std::chrono::nanoseconds MARGIN_HIT_DECAY{35'000};
    constexpr std::chrono::nanoseconds MIN_JIT_DELAY{500'000};
}

CMonitorFrameScheduler::CMonitorFrameScheduler(PHLMONITOR m) : m_monitor(m) {
    ;
}

CMonitorFrameScheduler::~CMonitorFrameScheduler() {
    if (m_compositeTimerSource) {
        wl_event_source_remove(m_compositeTimerSource);
        m_compositeTimerSource = nullptr;
    }
    m_compositeTimerFd.reset();

    if (m_compositeTimer) {
        m_compositeTimer->cancel();
        if (EventLoop::mgr())
            EventLoop::mgr()->removeTimer(m_compositeTimer);
        m_compositeTimer.reset();
    }
}

std::chrono::nanoseconds CMonitorFrameScheduler::baseSafetyMargin(std::chrono::nanoseconds interval) const {
    return std::clamp(interval / 6, MIN_SAFETY_MARGIN, MAX_BASE_SAFETY_MARGIN);
}

void CMonitorFrameScheduler::cancelCompositeTimer() {
    if (!m_compositeTimerArmed)
        return;

    m_compositeTimerArmed = false;
    if (m_compositeTimerFd.isValid()) {
        itimerspec zero{};
        timerfd_settime(m_compositeTimerFd.get(), 0, &zero, nullptr);
    }
    if (m_compositeTimer)
        m_compositeTimer->updateTimeout(std::nullopt);
}

bool CMonitorFrameScheduler::armCompositeTimer(stc::time_point wakeAt, std::chrono::nanoseconds delay) {
    if (!m_compositeTimerFd.isValid() && Core::compositor() && Core::compositor()->m_wlEventLoop) {
        const int fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        if (fd >= 0) {
            auto* src = wl_event_loop_add_fd(
                Core::compositor()->m_wlEventLoop, fd, WL_EVENT_READABLE,
                [](int tfd, uint32_t, void* data) -> int {
                    uint64_t expirations = 0;
                    while (read(tfd, &expirations, sizeof(expirations)) == sizeof(expirations))
                        ;
                    auto* self = sc<CMonitorFrameScheduler*>(data);
                    if (self->m_compositeTimerArmed)
                        self->onCompositeTimer();
                    return 0;
                },
                this);
            if (src) {
                m_compositeTimerFd     = Hyprutils::OS::CFileDescriptor{fd};
                m_compositeTimerSource = src;
            } else {
                close(fd);
            }
        }
    }

    if (m_compositeTimerFd.isValid()) {
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(wakeAt.time_since_epoch()).count();
        itimerspec its{};
        its.it_value.tv_sec  = ns / 1'000'000'000LL;
        its.it_value.tv_nsec = std::max<long>(1, ns % 1'000'000'000LL);
        if (timerfd_settime(m_compositeTimerFd.get(), TFD_TIMER_ABSTIME, &its, nullptr) == 0)
            return true;
    }

    if (!m_compositeTimer && EventLoop::mgr()) {
        m_compositeTimer =
            makeShared<EventLoop::CEventLoopTimer>(std::nullopt, [](SP<EventLoop::CEventLoopTimer>, void* data) { sc<CMonitorFrameScheduler*>(data)->onCompositeTimer(); }, this);
        EventLoop::mgr()->addTimer(m_compositeTimer);
    }
    if (m_compositeTimer) {
        m_compositeTimer->updateTimeout(delay);
        return true;
    }
    return false;
}

bool CMonitorFrameScheduler::newSchedulingEnabled() {
    static auto PENABLENEW = CConfigValue<Config::BOOL>("render:new_render_scheduling");

    return *PENABLENEW && Render::renderer()->explicitSyncSupported() && m_monitor && !m_monitor->m_directScanoutIsActive;
}

bool CMonitorFrameScheduler::usesFenceTiming() {
    return newSchedulingEnabled();
}

void CMonitorFrameScheduler::tryOverlapThirdFrame(const PHLMONITOR& pMonitor) {
    // Only pre-render a third frame when the monitor actually has pending work; otherwise
    // keep frame-event scheduling active so we never stall waiting on a nonexistent present.
    if (!pMonitor->m_damage.hasChanged() && !pMonitor->m_output->needsFrame && pMonitor->m_forceFullFrames == 0) {
        m_renderAtFrame = true;
        return;
    }

    LOG(Log::TRACE, "CMonitorFrameScheduler: {} -> overlapping frame (hysteresis={}).", pMonitor->m_name, m_tripleBufferFrames);

    cancelCompositeTimer();
    const auto NOW = stc::now();

    // get a ref to ourselves. renderMonitor can destroy this scheduler if it decides to perform a monitor reload
    auto self           = m_self;
    m_stagingThird      = true;
    m_thirdSyncDone     = false;
    m_armedInFenceToken = 0;

    std::optional<stc::time_point> stagedTarget;
    if (!pMonitor->m_vrrActive && !pMonitor->m_tearingState.activelyTearing && pMonitor->m_hasPresentTime) {
        const auto INTERVAL = pMonitor->refreshInterval();
        auto       target   = pMonitor->predictNextPresentTime(NOW);
        if (m_presentingFrame && m_presentingFrame->targetVBlank.has_value())
            target = std::max(target, *m_presentingFrame->targetVBlank + INTERVAL);
        stagedTarget = target;
    }

    m_stagedFrame = SInFlightFrame{
        .scheduledWakeup = NOW,
        .renderBegun     = NOW,
        .targetVBlank    = stagedTarget,
        .jitDeferred     = false,
    };

    Render::renderer()->renderMonitor(pMonitor, false);

    if (!self)
        return;

    m_stagingThird = false;

    if (pMonitor->m_commitCoordinator->hasStagedRender()) {
        m_pendingThird  = true;
        m_renderAtFrame = false;
        onFinishRender();
    } else {
        m_pendingThird  = false;
        m_renderAtFrame = true;
        m_stagedFrame.reset();
    }
}

void CMonitorFrameScheduler::onSyncFired() {
    const auto PMONITOR = m_monitor.lock();
    if (!PMONITOR || !newSchedulingEnabled())
        return;

    const auto& ACTIVE_FRAME  = m_pendingThird ? m_stagedFrame : m_presentingFrame;
    const auto  NOW           = stc::now();
    const auto  FENCE_ELAPSED = ACTIVE_FRAME ? std::max(NOW - ACTIVE_FRAME->scheduledWakeup, NOW - ACTIVE_FRAME->renderBegun) : std::chrono::nanoseconds(0);
    const auto  INTERVAL      = PMONITOR->refreshInterval();

    // Always record wakeup-to-fence duration directly when the explicit sync fence signals:
    // this captures wakeup lateness + CPU submit + true GPU completion on the exact frame,
    // and never drops samples on Intel RC6/turbo GL_GPU_DISJOINT_EXT events.
    m_journal.record(FENCE_ELAPSED, NOW, true);

    const auto EMA    = m_journal.ema();
    const bool MISSED = FENCE_ELAPSED >= INTERVAL;
    const bool HEAVY  = EMA >= (INTERVAL * 85) / 100;

    if (PMONITOR->m_commitCoordinator->asyncEnabled() && !PMONITOR->m_commitCoordinator->supportsQueuedOverlap()) {
        m_tripleBufferFrames = 0;
        m_renderAtFrame      = true;
        return;
    }

    if (MISSED || HEAVY)
        m_tripleBufferFrames = TRIPLE_BUFFER_HYSTERESIS_FRAMES;
    else if (m_tripleBufferFrames > 0 && FENCE_ELAPSED < (INTERVAL * 65) / 100 && EMA < (INTERVAL * 70) / 100)
        --m_tripleBufferFrames;

    if (m_pendingThird) {
        // Staged Frame N+1 finished GPU execution while Frame N is still awaiting vblank;
        // remember this so onPresented() can immediately overlap Frame N+2 after committing N+1.
        m_thirdSyncDone = true;
        return;
    }

    if (!MISSED && m_tripleBufferFrames == 0) {
        LOG(Log::TRACE, "CMonitorFrameScheduler: {} -> onSyncFired, didn't miss.", PMONITOR->m_name);
        m_renderAtFrame = true;
        return;
    }

    tryOverlapThirdFrame(PMONITOR);
}

void CMonitorFrameScheduler::onPresented(stc::time_point presentTime) {
    const auto PMONITOR = m_monitor.lock();
    if (!PMONITOR)
        return;

    ++m_presentCount;

    if (!newSchedulingEnabled())
        return;

    const auto PRESENTED_FRAME = std::exchange(m_presentingFrame, std::nullopt);
    if (PRESENTED_FRAME && PRESENTED_FRAME->targetVBlank.has_value()) {
        const auto TARGET   = *PRESENTED_FRAME->targetVBlank;
        const auto INTERVAL = PMONITOR->refreshInterval();
        const bool MISSED   = INTERVAL.count() > 0 && presentTime > TARGET + INTERVAL / 2;
        if (MISSED && (presentTime - TARGET) < INTERVAL * 10)
            m_droppedVBlanks += sc<uint64_t>(((presentTime - TARGET).count() + INTERVAL.count() / 2) / INTERVAL.count());

        if (PRESENTED_FRAME->jitDeferred) {
            const auto BASE_MAR = baseSafetyMargin(INTERVAL);
            if (MISSED) {
                m_safetyMargin = std::min(std::max(m_safetyMargin, BASE_MAR) + MARGIN_MISS_BUMP, (INTERVAL * 60) / 100);
                LOG(Log::TRACE, "CMonitorFrameScheduler: {} -> missed target vblank, safetyMargin={:.2f}ms", PMONITOR->m_name, m_safetyMargin.count() / 1e6);
            } else {
                m_safetyMargin = std::max(BASE_MAR, m_safetyMargin - MARGIN_HIT_DECAY);
            }
        }
    }

    if (!m_pendingThird) {
        m_renderAtFrame = true;
        return;
    }

    LOG(Log::TRACE, "CMonitorFrameScheduler: {} -> onPresented, committing staged frame (thirdSyncDone={}).", PMONITOR->m_name, m_thirdSyncDone);

    const bool THIRD_ALREADY_DONE = m_thirdSyncDone;
    m_pendingThird                = false;
    m_thirdSyncDone               = false;

    EventLoop::mgr()->doLater([m = PHLMONITORREF{PMONITOR}, self = m_self, THIRD_ALREADY_DONE] {
        if (!m || !m->m_output)
            return;

        auto       ml = m.lock();
        const bool OK = Render::renderer()->commitPendingAndDoExplicitSync(ml);

        if (!self)
            return;

        if (!OK) {
            LOG(Log::WARN, "CMonitorFrameScheduler: {} -> staged commit failed, restoring frame-event scheduling", ml->m_name);
            self->m_stagedFrame.reset();
            self->m_pendingThird  = false;
            self->m_thirdSyncDone = false;
            self->m_renderAtFrame = true;
            return;
        }

        self->m_presentingFrame = std::exchange(self->m_stagedFrame, std::nullopt);
        self->m_renderAtFrame   = true;

        if (THIRD_ALREADY_DONE && self->m_tripleBufferFrames > 0 && self->canRender() && self->newSchedulingEnabled()) {
            self->tryOverlapThirdFrame(ml);
            return;
        }

        if (ml->m_damage.hasChanged() || ml->m_output->needsFrame || self->m_tripleBufferFrames > 0)
            ml->scheduleFrame();
    });
}

void CMonitorFrameScheduler::onPresentFailed() {
    const auto PMONITOR = m_monitor.lock();

    cancelCompositeTimer();
    m_presentingFrame.reset();
    m_stagedFrame.reset();
    m_pendingThird           = false;
    m_thirdSyncDone          = false;
    m_stagingThird           = false;
    m_armedInFenceToken      = 0;
    m_inFencePendingDelivery = false;
    m_inFenceAlreadyFired    = false;
    m_sync.reset();
    m_renderAtFrame = true;

    if (!PMONITOR)
        return;

    if (PMONITOR->m_commitCoordinator)
        PMONITOR->m_commitCoordinator->takeStagedRender();

    PMONITOR->m_damage.damageEntire();
    PMONITOR->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_RENDER_MONITOR);
}

void CMonitorFrameScheduler::executeFrame(bool jitDeferred) {
    const auto PMONITOR = m_monitor.lock();
    if (!PMONITOR)
        return;

    LOG(Log::TRACE, "CMonitorFrameScheduler: {} -> executing frame (jit={}).", PMONITOR->m_name, jitDeferred);

    const auto NOW = stc::now();
    if (!jitDeferred || !m_presentingFrame) {
        SInFlightFrame frame;
        frame.scheduledWakeup = NOW;
        frame.renderBegun     = NOW;
        if (m_presentingFrame)
            frame.targetVBlank = m_presentingFrame->targetVBlank;
        frame.jitDeferred = jitDeferred;
        m_presentingFrame = frame;
    } else {
        m_presentingFrame->renderBegun = NOW;
        m_presentingFrame->jitDeferred = true;
    }

    // get a ref to ourselves. renderMonitor can destroy this scheduler if it decides to perform a monitor reload
    // FIXME: this is horrible. "renderMonitor" should not be able to do that.
    auto self           = m_self;
    m_armedInFenceToken = 0;

    PMONITOR->m_deferFrameCallbacks = jitDeferred;
    Render::renderer()->renderMonitor(PMONITOR);
    PMONITOR->m_deferFrameCallbacks = false;

    if (!PMONITOR->m_output || (!PMONITOR->m_output->pendingPageFlip() && !PMONITOR->m_commitCoordinator->hasPendingCommit())) {
        PMONITOR->flushDeferredFrameCallbacks(Time::steadyNow());
        m_presentingFrame.reset();
        return;
    }

    if (!self)
        return;

    if (!PMONITOR->m_directScanoutIsActive)
        onFinishRender();
}

void CMonitorFrameScheduler::onCompositeTimer() {
    m_compositeTimerArmed = false;

    const auto PMONITOR = m_monitor.lock();
    if (!PMONITOR || !canRender())
        return;

    if (!newSchedulingEnabled()) {
        PMONITOR->m_lastPresentationTimer.reset();
        Render::renderer()->renderMonitor(PMONITOR);
        return;
    }

    if (!m_renderAtFrame)
        return;

    executeFrame(true);
}

void CMonitorFrameScheduler::notifyHeavyTransition() {
    // Full-screen transitions (such as workspace switches) invalidate prior
    // small-damage render-time predictions: render immediately without JIT
    // sleep and allow brief frame overlap while the GPU ramps clocks.
    m_idleWakeGuardFrames = std::max(m_idleWakeGuardFrames, 2);

    const auto PMONITOR = m_monitor.lock();
    if (PMONITOR && PMONITOR->m_commitCoordinator && (!PMONITOR->m_commitCoordinator->asyncEnabled() || PMONITOR->m_commitCoordinator->supportsQueuedOverlap()))
        m_tripleBufferFrames = std::max(m_tripleBufferFrames, 4);

    if (m_compositeTimerArmed) {
        cancelCompositeTimer();
        m_presentingFrame.reset();
    }
}

CMonitorFrameScheduler::SFramePlan CMonitorFrameScheduler::planFrame(const PHLMONITOR& pMonitor, stc::time_point now) {
    SFramePlan plan;
    const auto INTERVAL = pMonitor->refreshInterval();
    const auto BASE_MAR = baseSafetyMargin(INTERVAL);
    if (m_safetyMargin < BASE_MAR)
        m_safetyMargin = BASE_MAR;

    // Just-in-time vblank-delayed compositing during continuous fixed-rate VSync:
    // skip delay after any idle gap (>= 1 refresh cycle) for zero interactive wake latency,
    // during VRR/tearing/mirrors, or while dynamic triple buffering is active.
    // Note: DRM vblank timestamps refer to the start of active scanout (end of vblank),
    // which can be ~0.5-1.5ms ahead of now when the vblank IRQ fires.
    const bool FIXED_VSYNC   = !pMonitor->m_vrrActive && !pMonitor->m_tearingState.activelyTearing && !pMonitor->isMirror() && m_tripleBufferFrames == 0 && !m_pendingThird;
    const auto SINCE_PRESENT = now - pMonitor->m_lastPresentTime;
    if (pMonitor->m_hasPresentTime && SINCE_PRESENT > std::chrono::milliseconds(500))
        m_idleWakeGuardFrames = 2;
    const bool IDLE_GUARD = m_idleWakeGuardFrames > 0;
    if (IDLE_GUARD)
        --m_idleWakeGuardFrames;

    const bool CONTINUOUS_PRESENT = pMonitor->m_hasPresentTime && SINCE_PRESENT > -(INTERVAL / 2) && SINCE_PRESENT < INTERVAL;
    const bool FRESH_PRESENT      = pMonitor->m_hasPresentTime && SINCE_PRESENT > -(INTERVAL / 2) && SINCE_PRESENT < INTERVAL * 4;
    const bool CAN_JIT            = FIXED_VSYNC && CONTINUOUS_PRESENT && !IDLE_GUARD;

    auto       nextVBlank = pMonitor->m_hasPresentTime ? pMonitor->predictNextPresentTime(now) : (now + INTERVAL);
    bool       rolledPast = false;
    if (FIXED_VSYNC && pMonitor->m_hasPresentTime) {
        const auto CYCLES = SINCE_PRESENT > std::chrono::nanoseconds(0) ? (SINCE_PRESENT / INTERVAL) + 1 : 1;
        if (FRESH_PRESENT && CYCLES <= 4) {
            nextVBlank = pMonitor->m_lastPresentTime + CYCLES * INTERVAL;
        } else if (pMonitor->m_output) {
            if (const auto aqVBlank = pMonitor->m_output->nextVBlank(); aqVBlank.has_value() && *aqVBlank > now && (*aqVBlank - now) <= INTERVAL + std::chrono::milliseconds(2))
                nextVBlank = *aqVBlank;
        }

        // Only advance to the following vblank when even the minimum render duration plus
        // base safety margin cannot fit before nextVBlank. When remaining time lies between
        // that minimum floor and predictedRenderTime() + m_safetyMargin, dispatch immediately
        // targeting the current nextVBlank instead of guaranteeing a skipped refresh cycle.
        const auto MIN_FEASIBLE = m_journal.hasSamples() ? std::min(m_journal.minEstimate() + BASE_MAR, (INTERVAL * 75) / 100) : std::chrono::nanoseconds(2'000'000);
        if ((nextVBlank - now) < MIN_FEASIBLE) {
            nextVBlank += INTERVAL;
            rolledPast = true;
        }
    }

    plan.targetVBlank    = nextVBlank;
    plan.hasTargetVBlank = pMonitor->m_hasPresentTime && FIXED_VSYNC;
    plan.rolledPast      = rolledPast;

    if (CAN_JIT || (FIXED_VSYNC && rolledPast && !IDLE_GUARD)) {
        const auto PREDICTED = m_journal.hasSamples() ? predictedRenderTime() : std::min(INTERVAL / 2, std::chrono::nanoseconds(4'000'000));
        const auto LEAD      = PREDICTED + m_safetyMargin;
        const auto MAX_LEAD  = (INTERVAL * 85) / 100;

        if (LEAD < MAX_LEAD) {
            const auto WAKE_AT = nextVBlank - LEAD;
            const auto DELAY   = WAKE_AT - now;
            if (DELAY > MIN_JIT_DELAY) {
                plan.wakeAt   = WAKE_AT;
                plan.deferJit = true;
            }
        }
    }

    return plan;
}

void CMonitorFrameScheduler::onFrame() {
    const auto PMONITOR = m_monitor.lock();
    if (!PMONITOR || !canRender())
        return;

    PMONITOR->recheckSolitary();

    PMONITOR->m_tearingState.busy = false;

    if (PMONITOR->m_tearingState.activelyTearing && PMONITOR->m_solitaryClient.lock() /* can be invalidated by a recheck */) {
        cancelCompositeTimer();

        if (!PMONITOR->m_tearingState.frameScheduledWhileBusy)
            return; // we did not schedule a frame yet to be displayed, but we are tearing. Why render?

        PMONITOR->m_tearingState.nextRenderTorn          = true;
        PMONITOR->m_tearingState.frameScheduledWhileBusy = false;
    }

    if (!newSchedulingEnabled()) {
        cancelCompositeTimer();
        PMONITOR->m_lastPresentationTimer.reset();

        Render::renderer()->renderMonitor(PMONITOR);
        return;
    }

    if (!m_renderAtFrame) {
        LOG(Log::TRACE, "CMonitorFrameScheduler: {} -> frame event, but m_renderAtFrame = false.", PMONITOR->m_name);
        return;
    }

    // Already waiting on the JIT composite deadline for this vblank; let intermediate
    // client commits and input accumulate until the timer fires.
    if (m_compositeTimerArmed)
        return;

    if (PMONITOR->m_commitCoordinator->hasPendingCommit() && m_presentingFrame.has_value() && m_tripleBufferFrames == 0)
        return;

    const auto NOW  = stc::now();
    const auto PLAN = planFrame(PMONITOR, NOW);

    if (PLAN.deferJit) {
        const auto DELAY = PLAN.wakeAt - NOW;
        if (armCompositeTimer(PLAN.wakeAt, DELAY)) {
            m_compositeTimerArmed = true;
            m_presentingFrame     = SInFlightFrame{
                .scheduledWakeup = PLAN.wakeAt,
                .renderBegun     = PLAN.wakeAt,
                .targetVBlank    = PLAN.targetVBlank,
                .jitDeferred     = true,
            };
            LOG(Log::TRACE, "CMonitorFrameScheduler: {} -> JIT defer {:.2f}ms (pred={:.2f}ms, margin={:.2f}ms, rolled={})", PMONITOR->m_name, DELAY.count() / 1e6,
                predictedRenderTime().count() / 1e6, m_safetyMargin.count() / 1e6, PLAN.rolledPast);
            return;
        }
    }

    SInFlightFrame frame;
    if (PLAN.hasTargetVBlank)
        frame.targetVBlank = PLAN.targetVBlank;
    m_presentingFrame = frame;
    executeFrame(false);
}

void CMonitorFrameScheduler::armInFenceWatch(uint64_t token) {
    m_armedInFenceToken      = token;
    m_inFencePendingDelivery = false;
    m_inFenceAlreadyFired    = false;
}

void CMonitorFrameScheduler::onInFenceWatchFired(uint64_t token) {
    if (token == 0 || token != m_armedInFenceToken)
        return;

    if (m_inFencePendingDelivery) {
        m_armedInFenceToken      = 0;
        m_inFencePendingDelivery = false;
        m_inFenceAlreadyFired    = false;
        onSyncFired();
    } else {
        m_inFenceAlreadyFired = true;
    }
}

void CMonitorFrameScheduler::onFinishRender() {
    const auto PMONITOR = m_monitor.lock();
    if (m_armedInFenceToken != 0) {
        m_sync.reset();
        if (m_inFenceAlreadyFired) {
            m_armedInFenceToken      = 0;
            m_inFencePendingDelivery = false;
            m_inFenceAlreadyFired    = false;
            onSyncFired();
        } else {
            m_inFencePendingDelivery = true;
        }
        return;
    }

    if (PMONITOR && PMONITOR->m_inFence.isValid()) {
        m_sync.reset();
        auto fd = PMONITOR->m_inFence.duplicate();
        if (fd.isValid()) {
            EventLoop::mgr()->doOnReadable(std::move(fd), [this, self = m_self] {
                if (!self)
                    return;
                onSyncFired();
            });
            return;
        }
    }

    m_sync = Render::renderer()->createSyncFDManager(); // this destroys the old sync
    if (!m_sync || !m_sync->isValid()) {
        LOG(Log::ERR, "CMonitorFrameScheduler: explicit sync failed, falling back to frame events");
        m_sync.reset();
        m_renderAtFrame = true;
        return;
    }

    EventLoop::mgr()->doOnReadable(m_sync->fd().duplicate(), [this, self = m_self] {
        if (!self) // might've gotten destroyed
            return;
        onSyncFired();
    });
}

bool CMonitorFrameScheduler::canRender() {
    if (!Core::compositor()->isSessionActive()) {
        LOG(Log::WARN, "Attempted to render frame on inactive session!");
        return false; // cannot draw on session inactive (different tty)
    }

    if (!m_monitor->m_enabled)
        return false;

    if (!m_monitor->m_commitCoordinator->canBeginFrame())
        return false;

    return true;
}
