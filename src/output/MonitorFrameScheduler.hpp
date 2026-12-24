#pragma once

#include "Monitor.hpp"
#include "RenderJournal.hpp"
#include "../render/SyncFDManager.hpp"

#include <chrono>
#include <hyprutils/os/FileDescriptor.hpp>

struct wl_event_source;

namespace EventLoop {
    class CEventLoopTimer;
}
class CFrameSchedulerPacingTest;
class CPacingAndTimersTest;
class ScalingOverlayAndAsyncQueue;

namespace Monitor {
    class CMonitorFrameScheduler {
      public:
        using stc = std::chrono::steady_clock;

        CMonitorFrameScheduler(PHLMONITOR m);
        ~CMonitorFrameScheduler();

        CMonitorFrameScheduler(const CMonitorFrameScheduler&)            = delete;
        CMonitorFrameScheduler(CMonitorFrameScheduler&&)                 = delete;
        CMonitorFrameScheduler& operator=(const CMonitorFrameScheduler&) = delete;
        CMonitorFrameScheduler& operator=(CMonitorFrameScheduler&&)      = delete;

        void                    onSyncFired();
        void                    armInFenceWatch(uint64_t token);
        void                    onInFenceWatchFired(uint64_t token);
        void                    onPresented(stc::time_point presentTime = stc::now());
        void                    onPresentFailed();
        void                    onFrame();
        void                    notifyHeavyTransition();
        void                    recordRenderTime(std::chrono::nanoseconds renderTime, stc::time_point now, bool fromGpu = false) {
            m_journal.record(renderTime, now, fromGpu);
        }
        std::chrono::nanoseconds predictedRenderTime() const {
            return m_journal.predicted();
        }
        std::chrono::nanoseconds minRenderTime() const {
            return m_journal.minEstimate();
        }
        std::chrono::nanoseconds safetyMargin() const {
            return m_safetyMargin;
        }
        uint64_t presentCount() const {
            return m_presentCount;
        }
        uint64_t droppedVBlanks() const {
            return m_droppedVBlanks;
        }
        int tripleBufferFrames() const {
            return m_tripleBufferFrames;
        }
        bool isStagingThirdFrame() const {
            return m_stagingThird;
        }
        bool                           usesFenceTiming();
        std::optional<stc::time_point> targetVBlank() const {
            const auto& frame = m_stagingThird ? m_stagedFrame : m_presentingFrame;
            return frame ? frame->targetVBlank : std::nullopt;
        }

      private:
        struct SInFlightFrame {
            stc::time_point                scheduledWakeup;
            stc::time_point                renderBegun;
            std::optional<stc::time_point> targetVBlank;
            bool                           jitDeferred = false;
        };

        struct SFramePlan {
            stc::time_point targetVBlank{};
            stc::time_point wakeAt{};
            bool            hasTargetVBlank = false;
            bool            deferJit        = false;
            bool            rolledPast      = false;
        };

        bool                           canRender();
        SFramePlan                     planFrame(const PHLMONITOR& pMonitor, stc::time_point now);
        void                           onFinishRender();
        bool                           newSchedulingEnabled();
        void                           executeFrame(bool jitDeferred);
        void                           tryOverlapThirdFrame(const PHLMONITOR& pMonitor);
        void                           onCompositeTimer();
        void                           cancelCompositeTimer();
        bool                           armCompositeTimer(stc::time_point wakeAt, std::chrono::nanoseconds delay);
        std::chrono::nanoseconds       baseSafetyMargin(std::chrono::nanoseconds interval) const;

        bool                           m_renderAtFrame          = true;
        bool                           m_pendingThird           = false;
        bool                           m_thirdSyncDone          = false;
        bool                           m_stagingThird           = false;
        bool                           m_compositeTimerArmed    = false;
        uint64_t                       m_armedInFenceToken      = 0;
        bool                           m_inFencePendingDelivery = false;
        bool                           m_inFenceAlreadyFired    = false;
        int                            m_tripleBufferFrames     = 0;
        int                            m_idleWakeGuardFrames    = 0;
        uint64_t                       m_presentCount           = 0;
        uint64_t                       m_droppedVBlanks         = 0;
        std::optional<SInFlightFrame>  m_presentingFrame;
        std::optional<SInFlightFrame>  m_stagedFrame;
        std::chrono::nanoseconds       m_safetyMargin{1'500'000};
        CRenderJournal                 m_journal;

        PHLMONITORREF                  m_monitor;

        Hyprutils::OS::CFileDescriptor m_compositeTimerFd;
        wl_event_source*               m_compositeTimerSource = nullptr;
        SP<EventLoop::CEventLoopTimer> m_compositeTimer;
        UP<Render::ISyncFDManager>     m_sync;

        WP<CMonitorFrameScheduler>     m_self;

        friend class CMonitor;
        friend class ::CFrameSchedulerPacingTest;
        friend class ::CPacingAndTimersTest;
        friend class ::ScalingOverlayAndAsyncQueue;
    };
}
