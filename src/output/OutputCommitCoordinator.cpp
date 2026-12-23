#include "OutputCommitCoordinator.hpp"

#include "Monitor.hpp"
#include "MonitorFrameScheduler.hpp"
#include "../config/ConfigValue.hpp"
#include "../eventLoop/EventLoopManager.hpp"
#include "../screenshare/ScreenshareManager.hpp"
#include "../protocols/PresentationTime.hpp"
#include "../protocols/types/Buffer.hpp"
#include "../render/Renderer.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../debug/log/Logger.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <utility>

using namespace Monitor;

#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
namespace {
    void lockOverlayBufferIfBackendLocked(WP<IHLBuffer>& overlayBuffer) {
        const auto buf = overlayBuffer.lock();
        if (!buf || !buf->lockedByBackend || buf->m_hlEvents.backendRelease)
            return;

        buf->lock();
        buf->onBackendRelease([wb = WP<IHLBuffer>{buf}] {
            if (wb)
                wb->unlock();
        });
        overlayBuffer.reset();
    }
}
#endif

COutputCommitCoordinator::COutputCommitCoordinator(CMonitor* monitor) : m_monitor(monitor) {
    ;
}

COutputCommitCoordinator::~COutputCommitCoordinator() {
    cancelPending();
}

bool COutputCommitCoordinator::asyncEnabled() const {
    static auto PASYNCCOMMIT = CConfigValue<Config::BOOL>("render:async_commit");

    return *PASYNCCOMMIT && m_monitor && m_monitor->m_output && (m_monitor->m_output->commitCapabilities() & Aquamarine::IOutput::AQ_OUTPUT_COMMIT_CAPABILITY_QUEUED);
}

bool COutputCommitCoordinator::supportsQueuedOverlap() const {
    return asyncEnabled();
}

bool COutputCommitCoordinator::canBeginFrame() const {
    const size_t limit = asyncEnabled() ? MAX_PENDING_COMMITS : 1;
    return m_pending.size() < limit;
}

bool COutputCommitCoordinator::hasPendingCommit() const {
    return !m_pending.empty();
}

std::deque<COutputCommitCoordinator::SFrame>::iterator COutputCommitCoordinator::findPending(uint64_t id) {
    return std::ranges::find_if(m_pending, [id](const SFrame& frame) { return frame.id == id; });
}

std::deque<COutputCommitCoordinator::SFrame>::const_iterator COutputCommitCoordinator::findPending(uint64_t id) const {
    return std::ranges::find_if(m_pending, [id](const SFrame& frame) { return frame.id == id; });
}

bool COutputCommitCoordinator::ownsCommit(uint64_t id) const {
    return id != 0 && findPending(id) != m_pending.end();
}

bool COutputCommitCoordinator::shouldForwardCommitEvent() const {
    return std::ranges::none_of(m_pending, [](const SFrame& frame) { return frame.id != 0; });
}

bool COutputCommitCoordinator::deferStateCommit() {
    if (m_pending.empty())
        return false;

    m_stateCommitPending = true;
    return true;
}

void COutputCommitCoordinator::stageRenderedDamage(const CRegion& damage, bool copyFBPrepared) {
    m_stagedRender = SStagedRender{
        .damage         = damage,
        .copyFBPrepared = copyFBPrepared,
    };
}

std::optional<COutputCommitCoordinator::SStagedRender> COutputCommitCoordinator::takeStagedRender() {
    return std::exchange(m_stagedRender, std::nullopt);
}

bool COutputCommitCoordinator::canSubmitAsync(const SFrame& frame) const {
    if (!asyncEnabled() || m_pending.size() >= MAX_PENDING_COMMITS)
        return false;

    const auto CAPS = m_monitor->m_output->commitCapabilities();
    if (frame.vrr && !(CAPS & Aquamarine::IOutput::AQ_OUTPUT_COMMIT_CAPABILITY_VRR))
        return false;
    if (frame.tearing && !(CAPS & Aquamarine::IOutput::AQ_OUTPUT_COMMIT_CAPABILITY_TEARING))
        return false;

    return true;
}

COutputCommitCoordinator::eSubmitResult COutputCommitCoordinator::submit(SFrame&& frame) {
    if (!m_monitor || !m_monitor->m_output) {
        if (m_monitor && PROTO::presentation)
            PROTO::presentation->discardUntagged(m_monitor->m_self.lock());
        return SUBMIT_FAILED;
    }

    const auto CAPS = m_monitor->m_output->commitCapabilities();

    LOG(Log::TRACE, "COutputCommitCoordinator: submit({}) with caps={}", m_monitor->m_name, sc<uint32_t>(CAPS));

    const bool isDeferredInitialCommit = m_monitor->m_deferInitialCommit;
    if (isDeferredInitialCommit)
        m_monitor->m_deferInitialCommit = false;

    // can't tear and modeset at the same time
    if (frame.tearing && m_monitor->m_output->state->needsReconfig())
        frame.tearing = false;

    if (isDeferredInitialCommit || !canSubmitAsync(frame)) {
        if (!m_pending.empty()) {
            LOG(Log::TRACE, "COutputCommitCoordinator: rejecting submit for {} while {} async commit(s) are pending", m_monitor->m_name, m_pending.size());
            if (PROTO::presentation)
                PROTO::presentation->discardUntagged(m_monitor->m_self.lock());
            failed(std::move(frame), true);
            return SUBMIT_FAILED;
        }

        const auto result = submitSynchronously(std::move(frame));
        if (isDeferredInitialCommit && result != SUBMIT_FAILED) {
            m_monitor->m_pendingInitialCursorUpdate = true;
            if (Render::renderer())
                Render::renderer()->scheduleSeamlessReadyFallback();
        }
        return result;
    }

    LOG(Log::TRACE, "COutputCommitCoordinator: submitting asynchronously for {} (pending={})", m_monitor->m_name, m_pending.size());

    Aquamarine::IOutput::SCommitOptions options;

    if (!frame.tearing && !frame.vrr && (CAPS & Aquamarine::IOutput::AQ_OUTPUT_COMMIT_CAPABILITY_TIMED)) {
        if (m_monitor->m_frameScheduler && m_monitor->m_frameScheduler->targetVBlank().has_value())
            options.targetPresentation = m_monitor->m_frameScheduler->targetVBlank();
        else
            options.targetPresentation = m_monitor->m_output->nextVBlank();
    }
    options.lateCursor = m_monitor->m_output->hasCursorPlane() && (CAPS & Aquamarine::IOutput::AQ_OUTPUT_COMMIT_CAPABILITY_LATE_CURSOR);

    const auto SUBMISSION = m_monitor->m_output->commitAsync(options);
    if (!SUBMISSION.id) {
        if (SUBMISSION.error == ENOTSUP && m_pending.empty())
            return submitSynchronously(std::move(frame));

        LOG(Log::TRACE, "Async output commit for {} rejected: {}", m_monitor->m_name, strerror(SUBMISSION.error));
        if (PROTO::presentation)
            PROTO::presentation->discardUntagged(m_monitor->m_self.lock());
        failed(std::move(frame), true);
        return SUBMIT_FAILED;
    }

    frame.id = SUBMISSION.id;
#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
    lockOverlayBufferIfBackendLocked(frame.overlayBuffer);
#endif
    if (frame.damage) {
        frame.damage->commit();
        frame.damage.reset();
    }
    const bool tearing = frame.tearing;
    const bool vrr     = frame.vrr;
    m_pending.push_back(std::move(frame));
    if (PROTO::presentation)
        PROTO::presentation->tagQueued(m_monitor->m_self.lock(), SUBMISSION.id, tearing, vrr);

    return SUBMIT_ASYNC;
}

COutputCommitCoordinator::eSubmitResult COutputCommitCoordinator::submitSynchronously(SFrame&& frame) {
    LOG(Log::TRACE, "COutputCommitCoordinator: submitting synchronously for {}", m_monitor->m_name);

    if (PROTO::presentation)
        PROTO::presentation->tagQueued(m_monitor->m_self.lock(), 0, frame.tearing, frame.vrr);

    bool ok = frame.kind == FRAME_DIRECT_SCANOUT ? m_monitor->m_output->commit() : m_monitor->m_state.commit();
    if (!ok && frame.kind == FRAME_COMPOSED && m_monitor->m_inFence.isValid()) {
        m_monitor->m_output->state->resetExplicitFences();
        ok = m_monitor->m_state.commit();
    }

    if (!ok) {
        if (PROTO::presentation)
            PROTO::presentation->discardQueued(m_monitor->m_self.lock(), 0);
        failed(std::move(frame), true);
        return SUBMIT_FAILED;
    }

    submitted(frame, false);
    return SUBMIT_SYNCHRONOUS;
}

void COutputCommitCoordinator::onCommitResult(const Aquamarine::IOutput::SCommitResult& result) {
    if (!result.id)
        return;

    const auto it = findPending(result.id);
    if (it == m_pending.end())
        return;

    if (result.status != Aquamarine::IOutput::AQ_OUTPUT_COMMIT_SUBMITTED) {
        auto frame = std::move(*it);
        m_pending.erase(it);
        if (PROTO::presentation)
            PROTO::presentation->discardQueued(m_monitor->m_self.lock(), result.id);
        LOG(Log::ERR, "Async output commit {} for {} failed: {}", result.id, m_monitor->m_name,
            result.status == Aquamarine::IOutput::AQ_OUTPUT_COMMIT_CANCELLED ? "cancelled" : strerror(result.error));
        failed(std::move(frame), false);
        flushDeferredStateCommit();
        return;
    }

    if (result.missedTarget)
        LOG(Log::TRACE, "Async output commit {} for {} missed its target", result.id, m_monitor->m_name);
    else
        LOG(Log::TRACE, "Async output commit {} for {} submitted successfully", result.id, m_monitor->m_name);

    it->submittedToBackend = true;
    submitted(*it, true);
    m_monitor->m_events.commit.emit();
}

void COutputCommitCoordinator::submitted(SFrame& frame, bool async) {
    LOG(Log::TRACE, "COutputCommitCoordinator: submitted {}, async={}", m_monitor->m_name, async);

    if (frame.damage)
        frame.damage->commit();

    if (frame.kind == FRAME_COMPOSED) {
#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
        lockOverlayBufferIfBackendLocked(frame.overlayBuffer);
        frame.overlayBuffer.reset();
#endif
        if (!frame.copyFBPrepared && m_monitor->resources())
            m_monitor->resources()->markMirrorFBStale(frame.renderedDamage);
        if (!m_monitor->m_mirrors.empty() && Render::renderer())
            Render::renderer()->damageMirrorsWith(m_monitor->m_self.lock(), frame.renderedDamage);
    } else if (!frame.copyFBPrepared && m_monitor->resources())
        m_monitor->resources()->markMirrorFBStale();

    if (frame.kind == FRAME_DIRECT_SCANOUT) {
        const auto CANDIDATE = frame.scanoutCandidate.lock();
        if (CANDIDATE) {
            if (m_monitor->m_lastScanout.expired())
                LOG(Log::DEBUG, "Entered a direct scanout to {:x}: \"{}\"", rc<uintptr_t>(CANDIDATE.get()), CANDIDATE->metadata().title());
            m_monitor->m_lastScanout           = CANDIDATE;
            m_monitor->m_directScanoutIsActive = true;
        }
    }

    if (!async && frame.kind == FRAME_COMPOSED)
        m_monitor->m_directScanoutIsActive = false;

    if (!async && Screenshare::mgr())
        Screenshare::mgr()->onOutputCommit(m_monitor->m_self.lock(), frame.copyFBPrepared);
}

void COutputCommitCoordinator::onPresented(uint64_t id, bool presented) {
    if (!id)
        return;

    const auto it = findPending(id);
    if (it == m_pending.end())
        return;

    if (presented && Screenshare::mgr())
        Screenshare::mgr()->onOutputCommit(m_monitor->m_self.lock(), it->copyFBPrepared);

    if (!presented) {
        auto frame = std::move(*it);
        m_pending.erase(it);
        failed(std::move(frame), false);
        flushDeferredStateCommit();
        return;
    }

    m_pending.erase(it);
    flushDeferredStateCommit();
}

void COutputCommitCoordinator::failed(SFrame&& frame, bool rollbackSwapchain) {
    LOG(Log::TRACE, "COutputCommitCoordinator: failed for {}", m_monitor->m_name);

    if (frame.damage)
        frame.damage->rollback();
    if (rollbackSwapchain && frame.rollbackSwapchain && m_monitor->m_output && m_monitor->m_output->swapchain)
        m_monitor->m_output->swapchain->rollback();

    if (m_monitor->m_output)
        m_monitor->m_output->state->resetExplicitFences();

    if (frame.kind == FRAME_DIRECT_SCANOUT) {
        if (frame.previousFormat) {
            m_monitor->m_drmFormat = *frame.previousFormat;
            m_monitor->m_output->state->setFormat(*frame.previousFormat);
        }
#ifdef AQUAMARINE_HAS_PLANE_BOXES
        if (m_monitor->m_output)
            m_monitor->m_output->state->clearPrimaryBox();
#endif
        m_monitor->m_output->state->setBuffer(nullptr);
        m_monitor->m_lastScanout.reset();
        m_monitor->m_previousFSWindow.reset();
    }
#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
    else if (frame.kind == FRAME_COMPOSED) {
        frame.overlayBuffer.reset();
        if (m_monitor->hasActiveOverlay())
            m_monitor->clearActiveOverlay(false);
    }
#endif

    m_monitor->m_tearingState.busy = false;
    m_monitor->m_damage.damageEntire();
    scheduleRecovery();
}

void COutputCommitCoordinator::scheduleRecovery() {
    if (!EventLoop::mgr())
        return;

    EventLoop::mgr()->doLater([monitor = m_monitor->m_self] {
        if (monitor)
            monitor->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_RENDER_MONITOR);
    });
}

void COutputCommitCoordinator::flushDeferredStateCommit() {
    if (!m_stateCommitPending || !m_pending.empty())
        return;

    m_stateCommitPending = false;
    if (!m_monitor->m_state.commit()) {
        m_monitor->m_damage.damageEntire();
        scheduleRecovery();
    }
}

void COutputCommitCoordinator::cancelPending() {
    m_stagedRender.reset();
    m_stateCommitPending = false;

    const auto MON = m_monitor ? m_monitor->m_self.lock() : nullptr;
    if (MON && PROTO::presentation)
        PROTO::presentation->discardUntagged(MON);

    while (!m_pending.empty()) {
        auto frame = std::move(m_pending.front());
        m_pending.pop_front();
        if (MON && PROTO::presentation)
            PROTO::presentation->discardQueued(MON, frame.id);
        if (frame.damage)
            frame.damage->rollback();
    }
}
