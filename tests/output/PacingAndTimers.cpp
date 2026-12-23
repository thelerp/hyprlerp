#include <Compositor.hpp>
#include <animation/AnimationManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/animation/AnimationTree.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <event/EventBus.hpp>
#include <eventLoop/EventLoopManager.hpp>
#include <eventLoop/EventLoopTimer.hpp>
#include <output/Monitor.hpp>
#include <output/MonitorFrameScheduler.hpp>
#include <output/OutputCommitCoordinator.hpp>
#include <output/RenderJournal.hpp>
#include <protocols/PresentationTime.hpp>
#include <protocols/types/Buffer.hpp>
#include <protocols/types/SurfaceState.hpp>
#include <protocols/types/SurfaceStateQueue.hpp>
#include <render/Framebuffer.hpp>
#include <render/Renderer.hpp>
#include <render/SyncFDManager.hpp>

#include <aquamarine/allocator/Swapchain.hpp>
#include <aquamarine/backend/Backend.hpp>
#include <aquamarine/output/Output.hpp>
#include <gtest/gtest.h>
#include <hyprutils/os/FileDescriptor.hpp>

#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <type_traits>
#include <unistd.h>

using namespace Monitor;
using namespace std::chrono_literals;

namespace {
    class CTimerPacingOutput : public Aquamarine::IOutput {
      public:
        CTimerPacingOutput() {
            swapchain = Aquamarine::CSwapchain::create(nullptr, nullptr);
            state->setEnabled(false);
        }

        bool commit() override {
            return true;
        }
        bool test() override {
            return true;
        }
        SP<Aquamarine::IBackendImplementation> getBackend() override {
            return nullptr;
        }
        std::vector<SDRMFormat> getRenderFormats() override {
            return {};
        }
        bool pendingPageFlip() override {
            return false;
        }
        bool pendingIdleFrame() override {
            return false;
        }
    };

    class CTimerPacingRenderer : public Render::IHyprRenderer {
      public:
        eType type() override {
            return RT_GL;
        }
        Render::SRenderResult endRender(const std::function<void()>&) override {
            return {};
        }
        void submitImplicitSync() override {}
        UP<Render::ISyncFDManager> createSyncFDManager() override {
            return nullptr;
        }
        WP<Render::IElementRenderer> elementRenderer() override {
            return nullptr;
        }
        SP<Render::ITexture> createStencilTexture(int, int) override {
            return nullptr;
        }
        SP<Render::ITexture> createTexture(bool) override {
            return nullptr;
        }
        SP<Render::ITexture> createTexture(uint32_t, uint8_t*, uint32_t, const Vector2D&, bool, bool) override {
            return nullptr;
        }
        SP<Render::ITexture> createTexture(const Aquamarine::SDMABUFAttrs&, bool, const NColorManagement::SColorRepresentation&) override {
            return nullptr;
        }
        SP<Render::ITexture> createTexture(int, int, unsigned char*) override {
            return nullptr;
        }
        SP<Render::ITexture> createTexture(cairo_surface_t*) override {
            return nullptr;
        }
        SP<Render::ITexture> createTexture(std::span<const float>, size_t) override {
            return nullptr;
        }
        bool explicitSyncSupported() override {
            return true;
        }
        bool fp16Supported() override {
            return false;
        }
        std::vector<SDRMFormat> getDRMFormats() override {
            return {};
        }
        std::vector<uint64_t> getDRMFormatModifiers(DRMFormat) override {
            return {};
        }
        SP<Render::IFramebuffer> createFB(const std::string&) override {
            return nullptr;
        }
        void disableScissor() override {}
        void blend(bool) override {}
        void drawShadow(Render::CRenderContext&, const CBox&, Math::SCornerRadii, float, int, const Config::CGradientValueData&, float,
                        const Render::SWindowRenderPresentation&) override {}
        void drawShadow(Render::CRenderContext&, const CBox&, Math::SCornerRadii, float, int, const Config::CGradientValueData&, const Config::CGradientValueData&, float, float,
                        const Render::SWindowRenderPresentation&) override {}
        void drawGlow(Render::CRenderContext&, const CBox&, Math::SCornerRadii, float, int, const Config::CGradientValueData&, int, float) override {}
        void drawGlow(Render::CRenderContext&, const CBox&, Math::SCornerRadii, float, int, const Config::CGradientValueData&, const Config::CGradientValueData&, float, int,
                      float) override {}
        void setViewport(int, int, int, int) override {}
        SP<Render::IFramebuffer> blurFramebuffer(Render::CRenderContext&, SP<Render::IFramebuffer>, float, const CRegion&, const Render::SBlurContext&) override {
            return nullptr;
        }
        void refreshBlurProvider() override {}
        void expandBlurDamage(CRegion&, float) const override {}
        bool blurProviderIsAnimated(Render::CRenderContext&) const override {
            return false;
        }
        bool blurProviderRequiresLiveBlur() const override {
            return false;
        }
        bool reloadShaders(const std::string&) override {
            return false;
        }

      private:
        void renderOffToMain(Render::CRenderContext&, SP<Render::IFramebuffer>) override {}
        SP<Render::IRenderbuffer> getOrCreateRenderbufferInternal(SP<Aquamarine::IBuffer>, uint32_t) override {
            return nullptr;
        }
    };

    class CTestSyncBuffer : public IHLBuffer {
      public:
        Aquamarine::eBufferCapability caps() override {
            return Aquamarine::BUFFER_CAPABILITY_NONE;
        }
        Aquamarine::eBufferType type() override {
            return Aquamarine::BUFFER_TYPE_MISC;
        }
        void update(const CRegion&) override {}
        bool isSynchronous() override {
            return false;
        }
        bool good() override {
            return true;
        }
    };

    Hyprutils::OS::CFileDescriptor makeUnsignaledEventFd() {
        return Hyprutils::OS::CFileDescriptor{eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)};
    }

    void signalEventFd(int fd) {
        const uint64_t val = 1;
        ASSERT_EQ(write(fd, &val, sizeof(val)), sc<ssize_t>(sizeof(val)));
    }
}

class CPacingAndTimersTest : public ::testing::Test {
  protected:
    void SetUp() override {
        m_previousCompositor   = std::move(Core::compositor());
        m_previousEventLoop    = std::move(EventLoop::mgr());
        m_previousRenderer     = std::move(Render::renderer());
        m_previousBus          = std::move(Event::bus());
        m_previousWatcher      = std::move(Config::watcher());
        m_previousConfig       = std::move(Config::mgr());
        m_previousAnimations   = std::move(Animation::mgr());
        m_previousTree         = std::move(Config::animationTree());
        m_previousPresentation = std::move(PROTO::presentation);

        Event::bus()            = makeUnique<Event::CEventBus>();
        Core::compositor()      = makeUnique<Core::CCompositor>(true);
        Config::watcher()       = makeUnique<Config::CConfigWatcher>();
        Config::mgr()           = makeUnique<Config::Lua::CConfigManager>();
        CConfigValueBase::flushCaches();
        Animation::mgr()        = makeUnique<Animation::CHyprAnimationManager>();
        Config::animationTree() = makeUnique<Config::CAnimationTreeController>();

        *CConfigValue<Config::BOOL>("render:new_render_scheduling").ptr() = true;
        *CConfigValue<Config::BOOL>("render:async_commit").ptr()          = false;

        m_display.reset(wl_display_create());
        ASSERT_TRUE(m_display);
        Core::compositor()->m_wlDisplay    = m_display.get();
        Core::compositor()->m_wlEventLoop  = wl_display_get_event_loop(m_display.get());
        Core::compositor()->m_drm.fd       = -1;
        Core::compositor()->m_instancePath = std::string(128, 'x');

        Aquamarine::SBackendImplementationOptions backend;
        backend.backendType             = Aquamarine::AQ_BACKEND_NULL;
        Core::compositor()->m_aqBackend = Aquamarine::CBackend::create({backend}, Aquamarine::SBackendOptions{});
        ASSERT_TRUE(Core::compositor()->m_aqBackend);
        Core::compositor()->m_sessionActive = true;

        EventLoop::mgr()    = makeUnique<EventLoop::CEventLoopManager>(m_display.get(), Core::compositor()->m_wlEventLoop);
        Render::renderer()  = makeUnique<CTimerPacingRenderer>();
        PROTO::presentation = makeUnique<CPresentationProtocol>(&wp_presentation_interface, 2, "pacing-timers-test");
        wl_event_source_timer_update(Render::renderer()->m_cursorTicker, 0);

        m_output                            = makeShared<CTimerPacingOutput>();
        m_monitor                           = makeShared<CMonitor>(m_output);
        m_monitor->m_self                   = m_monitor;
        m_monitor->m_name                   = "TEST-PACING-1";
        m_monitor->m_enabled                = true;
        m_monitor->m_refreshRate            = 60.F;
        m_monitor->m_size                   = {1920, 1080};
        m_monitor->m_pixelSize              = {1920, 1080};
        m_monitor->m_frameScheduler         = makeUnique<CMonitorFrameScheduler>(m_monitor);
        m_monitor->m_frameScheduler->m_self = WP<CMonitorFrameScheduler>(m_monitor->m_frameScheduler);
    }

    void TearDown() override {
        m_monitor.reset();
        m_output.reset();
        PROTO::presentation     = std::move(m_previousPresentation);
        Render::renderer()      = std::move(m_previousRenderer);
        EventLoop::mgr()        = std::move(m_previousEventLoop);
        Animation::mgr()        = std::move(m_previousAnimations);
        Config::animationTree() = std::move(m_previousTree);
        Config::mgr()           = std::move(m_previousConfig);
        Config::watcher()       = std::move(m_previousWatcher);
        if (Config::mgr())
            CConfigValueBase::flushCaches();
        Core::compositor() = std::move(m_previousCompositor);
        Event::bus()       = std::move(m_previousBus);
    }

    CMonitorFrameScheduler& sched() {
        return *m_monitor->m_frameScheduler;
    }

    CMonitorFrameScheduler::SFramePlan planFrameAt(CMonitorFrameScheduler::stc::time_point now) {
        return sched().planFrame(m_monitor, now);
    }

    void dispatchIdle() {
        wl_event_loop_dispatch_idle(Core::compositor()->m_wlEventLoop);
    }

    std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, wl_display_destroy};
    SP<CTimerPacingOutput>                                     m_output;
    PHLMONITOR                                                 m_monitor;

  private:
    UP<Core::CCompositor>                m_previousCompositor;
    UP<EventLoop::CEventLoopManager>     m_previousEventLoop;
    UP<Render::IHyprRenderer>            m_previousRenderer;
    UP<Event::CEventBus>                 m_previousBus;
    UP<Config::CConfigWatcher>           m_previousWatcher;
    UP<Config::IConfigManager>           m_previousConfig;
    UP<Animation::CHyprAnimationManager> m_previousAnimations;
    UP<Config::CAnimationTreeController> m_previousTree;
    UP<CPresentationProtocol>            m_previousPresentation;
};

TEST_F(CPacingAndTimersTest, TimerLeftUsPreserves64BitPrecisionBeyond16Seconds) {
    auto unarmed = makeShared<EventLoop::CEventLoopTimer>(std::nullopt, [](SP<EventLoop::CEventLoopTimer>, void*) {}, nullptr);
    static_assert(std::is_same_v<decltype(unarmed->leftUs()), int64_t>);
    EXPECT_EQ(unarmed->leftUs(), std::numeric_limits<int64_t>::max());

    auto timer60s   = makeShared<EventLoop::CEventLoopTimer>(std::chrono::seconds(60), [](SP<EventLoop::CEventLoopTimer>, void*) {}, nullptr);
    auto timer3600s = makeShared<EventLoop::CEventLoopTimer>(std::chrono::seconds(3600), [](SP<EventLoop::CEventLoopTimer>, void*) {}, nullptr);

    const int64_t left60s   = timer60s->leftUs();
    const int64_t left3600s = timer3600s->leftUs();

    EXPECT_GT(left60s, 59'500'000LL);
    EXPECT_LE(left60s, 60'000'000LL);

    EXPECT_GT(left3600s, 3'599'500'000LL);
    EXPECT_LE(left3600s, 3'600'000'000LL);

    // 32-bit float loses microsecond precision above 2^24 (~16.77s); verify 64-bit delta precision at 1 hour.
    auto          timer3600sPlus50us = makeShared<EventLoop::CEventLoopTimer>(std::chrono::seconds(3600) + std::chrono::microseconds(50),
                                                                              [](SP<EventLoop::CEventLoopTimer>, void*) {}, nullptr);
    const int64_t laterLeft          = timer3600sPlus50us->leftUs();
    const int64_t earlierLeft        = timer3600s->leftUs();
    EXPECT_GE(laterLeft - earlierLeft, 50LL);
}

TEST_F(CPacingAndTimersTest, EventLoopManagerDisarmsTimerFdWhenNoTimersAreArmed) {
    const int tfd = EventLoop::mgr()->timerFD();
    ASSERT_GE(tfd, 0);

    // No timers added: recalculation must leave timerfd completely disarmed (0s 0ns).
    EventLoop::mgr()->scheduleRecalc();
    dispatchIdle();

    itimerspec spec{};
    ASSERT_EQ(timerfd_gettime(tfd, &spec), 0);
    EXPECT_EQ(spec.it_value.tv_sec, 0);
    EXPECT_EQ(spec.it_value.tv_nsec, 0);

    // Unarmed timer keeps timerfd disarmed.
    auto unarmed = makeShared<EventLoop::CEventLoopTimer>(std::nullopt, [](SP<EventLoop::CEventLoopTimer>, void*) {}, nullptr);
    EventLoop::mgr()->addTimer(unarmed);
    dispatchIdle();
    ASSERT_EQ(timerfd_gettime(tfd, &spec), 0);
    EXPECT_EQ(spec.it_value.tv_sec, 0);
    EXPECT_EQ(spec.it_value.tv_nsec, 0);

    // Arming the timer arms timerfd.
    unarmed->updateTimeout(std::chrono::seconds(5));
    dispatchIdle();
    ASSERT_EQ(timerfd_gettime(tfd, &spec), 0);
    EXPECT_TRUE(spec.it_value.tv_sec > 0 || spec.it_value.tv_nsec > 0);

    // Cancelling or removing the timer disarms timerfd back to 0s 0ns.
    unarmed->cancel();
    dispatchIdle();
    ASSERT_EQ(timerfd_gettime(tfd, &spec), 0);
    EXPECT_EQ(spec.it_value.tv_sec, 0);
    EXPECT_EQ(spec.it_value.tv_nsec, 0);

    // Re-arm and then removeTimer directly.
    auto armed = makeShared<EventLoop::CEventLoopTimer>(std::chrono::seconds(5), [](SP<EventLoop::CEventLoopTimer>, void*) {}, nullptr);
    EventLoop::mgr()->addTimer(armed);
    dispatchIdle();
    ASSERT_EQ(timerfd_gettime(tfd, &spec), 0);
    EXPECT_TRUE(spec.it_value.tv_sec > 0 || spec.it_value.tv_nsec > 0);

    EventLoop::mgr()->removeTimer(armed);
    dispatchIdle();
    ASSERT_EQ(timerfd_gettime(tfd, &spec), 0);
    EXPECT_EQ(spec.it_value.tv_sec, 0);
    EXPECT_EQ(spec.it_value.tv_nsec, 0);
}

TEST_F(CPacingAndTimersTest, SurfaceStateCleanupCancelsAndRemovesCommitTimer) {
    const int tfd = EventLoop::mgr()->timerFD();
    ASSERT_GE(tfd, 0);

    {
        SSurfaceState state;
        state.timer = makeShared<EventLoop::CEventLoopTimer>(std::chrono::seconds(5), [](SP<EventLoop::CEventLoopTimer>, void*) {}, nullptr);
        EventLoop::mgr()->addTimer(state.timer);
        dispatchIdle();

        itimerspec spec{};
        ASSERT_EQ(timerfd_gettime(tfd, &spec), 0);
        EXPECT_TRUE(spec.it_value.tv_sec > 0 || spec.it_value.tv_nsec > 0);
    }

    dispatchIdle();
    itimerspec spec{};
    ASSERT_EQ(timerfd_gettime(tfd, &spec), 0);
    EXPECT_EQ(spec.it_value.tv_sec, 0);
    EXPECT_EQ(spec.it_value.tv_nsec, 0);
}

TEST_F(CPacingAndTimersTest, RenderJournalMinEstimateTracksMinimumAndDecaysSlowly) {
    CRenderJournal journal;
    EXPECT_EQ(journal.minEstimate(), 0ns);

    auto t = CRenderJournal::stc::now();
    journal.record(3ms, t, true);
    EXPECT_EQ(journal.minEstimate(), 3ms);

    // A short heavy burst raises predicted() quickly while minEstimate() decays slowly.
    for (int i = 0; i < 6; ++i) {
        t += 16ms;
        journal.record(12ms, t, true);
    }
    EXPECT_GE(journal.predicted(), 11ms);
    EXPECT_LT(journal.minEstimate(), 5ms);

    // Sustained heavy frames gradually decay minEstimate() upward over seconds.
    for (int i = 0; i < 200; ++i) {
        t += 16ms;
        journal.record(12ms, t, true);
    }
    EXPECT_GT(journal.minEstimate(), 8ms);

    // A new fast frame immediately pulls minEstimate() back down.
    t += 16ms;
    journal.record(2500us, t, true);
    EXPECT_EQ(journal.minEstimate(), 2500us);
}

TEST_F(CPacingAndTimersTest, FrameSchedulerIdleWakeBypassesJitSleep) {
    const auto interval = m_monitor->refreshInterval();
    const auto baseTime = CMonitorFrameScheduler::stc::now();

    // Seed continuous light render times (3ms) so predicted ~ 3ms, min ~ 3ms.
    auto sampleT = baseTime - 200ms;
    for (int i = 0; i < 8; ++i) {
        sched().recordRenderTime(3ms, sampleT, true);
        sampleT += interval;
    }

    m_monitor->m_hasPresentTime  = true;
    m_monitor->m_lastPresentTime = baseTime;

    // Continuous VSync (< 1 interval since last present) defers via JIT timer.
    const auto continuousPlan = planFrameAt(baseTime + 2ms);
    EXPECT_TRUE(continuousPlan.deferJit);
    EXPECT_FALSE(continuousPlan.rolledPast);
    EXPECT_EQ(continuousPlan.targetVBlank, baseTime + interval);

    // Idle wake (>= 1 full interval since last present) dispatches immediately without JIT sleep.
    const auto idleNow  = baseTime + interval + 2ms;
    const auto idlePlan = planFrameAt(idleNow);
    EXPECT_FALSE(idlePlan.deferJit);
    EXPECT_FALSE(idlePlan.rolledPast);
    EXPECT_TRUE(idlePlan.hasTargetVBlank);
    EXPECT_EQ(idlePlan.targetVBlank, baseTime + 2 * interval);
}

TEST_F(CPacingAndTimersTest, FrameSchedulerTightBudgetDispatchesImmediatelyInsteadOfRollingPast) {
    const auto interval = m_monitor->refreshInterval();
    const auto baseTime = CMonitorFrameScheduler::stc::now();

    // Seed fast minimum (2ms) followed by heavy frames (7ms) so:
    // minEstimate() ~ 2.2ms, baseSafetyMargin(16.67ms) = 2.5ms -> minFeasible ~ 4.7ms,
    // predicted() ~ 7-9ms, lead = predicted + safetyMargin ~ 10-12ms (< MAX_LEAD = 14.17ms).
    auto sampleT = baseTime - 160ms;
    sched().recordRenderTime(2ms, sampleT, true);
    for (int i = 0; i < 4; ++i) {
        sampleT += interval;
        sched().recordRenderTime(7ms, sampleT, true);
    }

    ASSERT_LT(sched().minRenderTime(), 3ms);
    ASSERT_GE(sched().predictedRenderTime(), 6ms);

    m_monitor->m_hasPresentTime  = true;
    m_monitor->m_lastPresentTime = baseTime;

    // Remaining time is 6ms: above minEstimate + baseSafetyMargin (~4.7ms) but below
    // predicted + safetyMargin (~10-12ms). Must dispatch immediately targeting current vblank.
    const auto tightNow  = baseTime + interval - 6ms;
    const auto tightPlan = planFrameAt(tightNow);
    EXPECT_FALSE(tightPlan.rolledPast);
    EXPECT_FALSE(tightPlan.deferJit);
    EXPECT_TRUE(tightPlan.hasTargetVBlank);
    EXPECT_EQ(tightPlan.targetVBlank, baseTime + interval);

    // Remaining time is 2ms: below minEstimate + baseSafetyMargin (~4.7ms). Must roll past
    // to the following vblank and JIT-defer.
    const auto impossibleNow  = baseTime + interval - 2ms;
    const auto impossiblePlan = planFrameAt(impossibleNow);
    EXPECT_TRUE(impossiblePlan.rolledPast);
    EXPECT_TRUE(impossiblePlan.deferJit);
    EXPECT_EQ(impossiblePlan.targetVBlank, baseTime + 2 * interval);
}

TEST_F(CPacingAndTimersTest, SurfaceStateQueueRetainsIndependentSyncFdsForSharedBuffer) {
    SP<IHLBuffer>      sharedBuffer = makeShared<CTestSyncBuffer>();
    sharedBuffer->lock();
    CSurfaceStateQueue queue;

    auto               efd1 = makeUnsignaledEventFd();
    auto               efd2 = makeUnsignaledEventFd();
    ASSERT_TRUE(efd1.isValid());
    ASSERT_TRUE(efd2.isValid());
    const int fd1Raw = efd1.get();
    const int fd2Raw = efd2.get();

    auto state1 = makeUnique<SSurfaceState>();
    state1->buffer = CHLBufferReference(sharedBuffer);
    state1->syncFds.emplace_back(std::move(efd1));

    auto state2 = makeUnique<SSurfaceState>();
    state2->buffer = CHLBufferReference(sharedBuffer);
    state2->syncFds.emplace_back(std::move(efd2));

    auto wp1 = queue.enqueue(std::move(state1));
    auto wp2 = queue.enqueue(std::move(state2));
    queue.lock(wp1, LOCK_REASON_FENCE);
    queue.lock(wp2, LOCK_REASON_FENCE);

    ASSERT_TRUE(wp1);
    ASSERT_TRUE(wp2);
    EXPECT_FALSE(wp1->fenceSignaled());
    EXPECT_FALSE(wp2->fenceSignaled());
    EXPECT_TRUE(wp1->isLocked());
    EXPECT_TRUE(wp2->isLocked());

    // Signaling commit 1's fence unlocks only commit 1; commit 2 retains its own unsignaled fence.
    signalEventFd(fd1Raw);
    EXPECT_TRUE(wp1->fenceSignaled());
    EXPECT_FALSE(wp2->fenceSignaled());

    queue.unlockFence(wp1);
    EXPECT_FALSE(wp1->isLocked());
    EXPECT_TRUE(wp2->isLocked());
    EXPECT_TRUE(queue.hasLocked(LOCK_REASON_FENCE));

    // Signaling commit 2's fence unlocks commit 2.
    signalEventFd(fd2Raw);
    EXPECT_TRUE(wp2->fenceSignaled());

    queue.unlockFence(wp2);
    EXPECT_FALSE(wp2->isLocked());
    EXPECT_FALSE(queue.hasLocked(LOCK_REASON_FENCE));
}
