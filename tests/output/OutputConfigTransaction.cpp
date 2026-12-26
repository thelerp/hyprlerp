#include <Compositor.hpp>
#include <animation/AnimationManager.hpp>
#include <config/ConfigValue.hpp>
#include <config/lua/ConfigManager.hpp>
#include <config/shared/animation/AnimationTree.hpp>
#include <config/shared/inotify/ConfigWatcher.hpp>
#include <config/shared/monitor/MonitorRule.hpp>
#include <config/shared/monitor/MonitorRuleManager.hpp>
#include <desktop/state/FocusState.hpp>
#include <desktop/state/WindowState.hpp>
#include <event/EventBus.hpp>
#include <eventLoop/EventLoopManager.hpp>
#include <ipc/s2/S2.hpp>
#include <notification/NotificationOverlay.hpp>
#include <output/Monitor.hpp>
#include <output/OutputConfigTransaction.hpp>
#include <output/OutputPreviewManager.hpp>
#include <protocols/OutputManagement.hpp>
#include <render/Framebuffer.hpp>
#include <render/Renderer.hpp>
#include <render/SyncFDManager.hpp>
#include <state/MonitorLayoutController.hpp>
#include <state/MonitorPositionController.hpp>
#include <state/MonitorState.hpp>

#include <aquamarine/allocator/Allocator.hpp>
#include <aquamarine/allocator/Swapchain.hpp>
#include <aquamarine/backend/Backend.hpp>
#include <aquamarine/output/Output.hpp>

#include <drm_fourcc.h>
#include <gtest/gtest.h>
#include <hyprutils/os/FileDescriptor.hpp>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <vector>

using namespace Monitor;
using namespace Config;
using namespace Hyprutils::OS;
using namespace std::chrono_literals;

namespace {

    class CTxDummyBuffer : public Aquamarine::IBuffer {
      public:
        CTxDummyBuffer(Vector2D sz, uint32_t fmt) : m_size(sz), m_format(fmt) {
            size = sz;
        }

        Aquamarine::eBufferCapability caps() override {
            return Aquamarine::BUFFER_CAPABILITY_DATAPTR;
        }
        Aquamarine::eBufferType type() override {
            return Aquamarine::BUFFER_TYPE_DMABUF;
        }
        void update(const CRegion&) override {}
        bool isSynchronous() override {
            return false;
        }
        bool good() override {
            return true;
        }
        Aquamarine::SDMABUFAttrs dmabuf() override {
            Aquamarine::SDMABUFAttrs attrs;
            attrs.success = true;
            attrs.size    = m_size;
            attrs.format  = m_format;
            attrs.planes  = 1;
            return attrs;
        }

      private:
        Vector2D m_size;
        uint32_t m_format = DRM_FORMAT_XRGB8888;
    };

    class CTxTestAllocator : public Aquamarine::IAllocator {
      public:
        SP<Aquamarine::IBuffer> acquire(const Aquamarine::SAllocatorBufferParams& params, SP<Aquamarine::CSwapchain>) override {
            const uint32_t fmt = params.format == DRM_FORMAT_INVALID ? DRM_FORMAT_XRGB8888 : params.format;
            return m_buffers.emplace_back(makeShared<CTxDummyBuffer>(params.size, fmt));
        }
        SP<Aquamarine::CBackend> getBackend() override {
            return Core::compositor()->m_aqBackend;
        }
        int drmFD() override {
            return -1;
        }
        Aquamarine::eAllocatorType type() override {
            return Aquamarine::AQ_ALLOCATOR_TYPE_DRM_DUMB;
        }

        std::vector<SP<Aquamarine::IBuffer>> m_buffers;
    };

    class CTxTestOutput : public Aquamarine::IOutput {
      public:
        CTxTestOutput(const std::string& outputName, SP<Aquamarine::IAllocator> allocator) {
            name      = outputName;
            swapchain = Aquamarine::CSwapchain::create(allocator, nullptr);
            state->setEnabled(true);
            state->setFormat(DRM_FORMAT_XRGB8888);
        }

        bool commit() override {
            ++m_commitCalls;
            if (m_commitPredicate)
                return m_commitPredicate(*this);
            return m_commitResult;
        }
        bool test() override {
            ++m_testCalls;
            if (m_testPredicate)
                return m_testPredicate(*this);
            return m_testResult;
        }
        SP<Aquamarine::IBackendImplementation> getBackend() override {
            if (Core::compositor() && Core::compositor()->m_aqBackend && !Core::compositor()->m_aqBackend->getImplementations().empty())
                return Core::compositor()->m_aqBackend->getImplementations().front();
            return nullptr;
        }
        std::vector<SDRMFormat> getRenderFormats() override {
            if (!m_renderFormats.empty())
                return m_renderFormats;
            return {SDRMFormat{.drmFormat = DRM_FORMAT_XRGB8888, .modifiers = {DRM_FORMAT_MOD_LINEAR}}};
        }
        bool pendingPageFlip() override {
            return false;
        }
        bool pendingIdleFrame() override {
            return false;
        }
        void scheduleFrame(const scheduleFrameReason) override {
            ++m_scheduleFrameCalls;
        }

        bool                                      m_testResult   = true;
        bool                                      m_commitResult = true;
        std::vector<SDRMFormat>                   m_renderFormats;
        std::function<bool(const CTxTestOutput&)> m_testPredicate;
        std::function<bool(const CTxTestOutput&)> m_commitPredicate;
        int                                       m_testCalls          = 0;
        int                                       m_commitCalls        = 0;
        int                                       m_scheduleFrameCalls = 0;
    };

    class CTxNoopFB : public Render::IFramebuffer {
      public:
        explicit CTxNoopFB(const std::string& name) : Render::IFramebuffer(name) {}
        void release() override {
            m_fbAllocated = false;
        }
        bool readPixels(CHLBufferReference, uint32_t, uint32_t, uint32_t, uint32_t) override {
            return false;
        }
        void bind() override {}
        void addStencil(SP<Render::ITexture>) override {}

      private:
        bool internalAlloc(int, int, DRMFormat) override {
            return true;
        }
    };

    class CTxMinimalRenderer : public Render::IHyprRenderer {
      public:
        using IHyprRenderer::createTexture;

        eType type() override {
            return RT_GL;
        }
        Render::SRenderResult endRender(const std::function<void()>&) override {
            return {};
        }
        void                       submitImplicitSync() override {}
        UP<Render::ISyncFDManager> createSyncFDManager() override {
            return nullptr;
        }
        WP<Render::IElementRenderer> elementRenderer() override {
            return {};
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
            return false;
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
        SP<Render::IFramebuffer> createFB(const std::string& name) override {
            return makeShared<CTxNoopFB>(name);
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
        void                      renderOffToMain(Render::CRenderContext&, SP<Render::IFramebuffer>) override {}
        SP<Render::IRenderbuffer> getOrCreateRenderbufferInternal(SP<Aquamarine::IBuffer>, uint32_t) override {
            return nullptr;
        }
    };

    CMonitorRule makeRule(const std::string& name, Vector2D res, float hz, float scale = 1.F, bool disabled = false, Vector2D offset = {0, 0}) {
        CMonitorRule rule;
        rule.m_name        = name;
        rule.m_resolution  = res;
        rule.m_refreshRate = hz;
        rule.m_scale       = scale;
        rule.m_disabled    = disabled;
        rule.m_offset      = offset;
        return rule;
    }

    SP<Aquamarine::SOutputMode> makeMode(Vector2D res, unsigned int refreshMhz, bool preferred = false) {
        return makeShared<Aquamarine::SOutputMode>(Aquamarine::SOutputMode{
            .pixelSize   = res,
            .refreshRate = refreshMhz,
            .preferred   = preferred,
        });
    }

    struct SWireMsg {
        uint32_t              objectID = 0;
        uint32_t              opcode   = 0;
        std::vector<uint32_t> payload;
    };

    std::vector<SWireMsg> readWire(int fd) {
        std::vector<uint8_t>      raw;
        std::array<uint8_t, 4096> buf{};
        for (;;) {
            const ssize_t n = recv(fd, buf.data(), buf.size(), MSG_DONTWAIT);
            if (n <= 0)
                break;
            raw.insert(raw.end(), buf.data(), buf.data() + n);
        }

        std::vector<SWireMsg> out;
        size_t                off = 0;
        while (off + 8 <= raw.size()) {
            uint32_t obj = 0, hdr = 0;
            std::memcpy(&obj, raw.data() + off, 4);
            std::memcpy(&hdr, raw.data() + off + 4, 4);
            const uint32_t sizeBytes = hdr >> 16;
            const uint32_t opcode    = hdr & 0xFFFF;
            if (sizeBytes < 8 || off + sizeBytes > raw.size())
                break;
            SWireMsg     m{.objectID = obj, .opcode = opcode};
            const size_t words = (sizeBytes - 8) / 4;
            m.payload.resize(words);
            if (words > 0)
                std::memcpy(m.payload.data(), raw.data() + off + 8, words * 4);
            out.push_back(std::move(m));
            off += sizeBytes;
        }
        return out;
    }

    bool hasDisplayError(const std::vector<SWireMsg>& msgs, uint32_t objectID, uint32_t code) {
        return std::ranges::any_of(
            msgs, [&](const SWireMsg& m) { return m.objectID == 1 && m.opcode == 0 && m.payload.size() >= 2 && m.payload[0] == objectID && m.payload[1] == code; });
    }

}

class COutputConfigTransactionTest : public ::testing::Test {
  protected:
    void SetUp() override {
        // Isolate XDG_STATE_HOME so confirmPreview() persistence never touches the real user's displays.json.
        if (const char* oldState = std::getenv("XDG_STATE_HOME")) {
            m_hadPrevStateHome = true;
            m_prevStateHome    = oldState;
        } else {
            m_hadPrevStateHome = false;
            m_prevStateHome.clear();
        }
        m_tempStateHome = std::filesystem::temp_directory_path() /
            ("hyprlerp_tx_state_" + std::to_string(::getpid()) + "_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::error_code ec;
        std::filesystem::create_directories(m_tempStateHome, ec);
        ::setenv("XDG_STATE_HOME", m_tempStateHome.c_str(), 1);

        m_prevCompositor   = std::move(Core::compositor());
        m_prevEventLoop    = std::move(EventLoop::mgr());
        m_prevBus          = std::move(Event::bus());
        m_prevConfig       = std::move(Config::mgr());
        m_prevWatcher      = std::move(Config::watcher());
        m_prevAnimations   = std::move(Animation::mgr());
        m_prevAnimTree     = std::move(Config::animationTree());
        m_prevMonitorState = std::move(State::monitorState());
        m_prevLayoutCtrl   = std::move(State::monitorLayoutController());
        m_prevPositionCtrl = std::move(State::monitorPositionController());
        m_prevMonitorRules = std::move(Config::monitorRuleMgr());
        m_prevWindowState  = std::move(Desktop::windowState());
        m_prevNotification = std::move(Notification::overlay());
        m_prevSocket2      = std::move(IPC::Socket2::sock());
        m_prevRenderer     = std::move(Render::renderer());
        m_prevOutputMgmt   = std::move(PROTO::outputManagement);
        m_prevPreviewMgr   = std::move(Monitor::outputPreviewMgr());

        Event::bus()       = makeUnique<Event::CEventBus>();
        Core::compositor() = makeUnique<Core::CCompositor>(true);
        Config::watcher()  = makeUnique<Config::CConfigWatcher>();
        Config::mgr()      = makeUnique<Config::Lua::CConfigManager>();
        CConfigValueBase::flushCaches();
        Animation::mgr()                   = makeUnique<Animation::CHyprAnimationManager>();
        Config::animationTree()            = makeUnique<Config::CAnimationTreeController>();
        State::monitorState()              = makeUnique<State::CMonitorStateTracker>();
        State::monitorLayoutController()   = makeUnique<State::CMonitorLayoutController>();
        State::monitorPositionController() = makeUnique<State::CMonitorPositionController>();
        Config::monitorRuleMgr()           = makeUnique<Config::CMonitorRuleManager>();
        Desktop::windowState()             = makeUnique<Desktop::CWindowState>();
        Notification::overlay()            = makeUnique<Notification::CNotificationOverlay>();
        IPC::Socket2::sock()               = makeUnique<IPC::Socket2::CSocket2>();

        m_display.reset(wl_display_create());
        ASSERT_TRUE(m_display);
        Core::compositor()->m_wlDisplay     = m_display.get();
        Core::compositor()->m_wlEventLoop   = wl_display_get_event_loop(m_display.get());
        Core::compositor()->m_drm.fd        = -1;
        Core::compositor()->m_instancePath  = std::string(128, 'x');
        Core::compositor()->m_sessionActive = true;

        Aquamarine::SBackendImplementationOptions backend;
        backend.backendType             = Aquamarine::AQ_BACKEND_NULL;
        Core::compositor()->m_aqBackend = Aquamarine::CBackend::create({backend}, Aquamarine::SBackendOptions{});
        ASSERT_TRUE(Core::compositor()->m_aqBackend);

        EventLoop::mgr()   = makeUnique<EventLoop::CEventLoopManager>(m_display.get(), Core::compositor()->m_wlEventLoop);
        Render::renderer() = makeUnique<CTxMinimalRenderer>();

        m_allocator = makeShared<CTxTestAllocator>();

        std::array<int, 2> sockets = {-1, -1};
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets.data()), 0);
        CFileDescriptor server{sockets[0]};
        m_clientSocket = CFileDescriptor{sockets[1]};
        m_client       = wl_client_create(m_display.get(), server.get());
        ASSERT_NE(m_client, nullptr);
        server.take();

        PROTO::outputManagement = makeUnique<COutputManagementProtocol>(&zwlr_output_manager_v1_interface, 4, "OutputManagement");
    }

    void TearDown() override {
        Monitor::outputPreviewMgr().reset();
        PROTO::outputManagement.reset();
        m_monitors.clear();
        m_outputs.clear();
        m_allocator.reset();

        if (m_client) {
            wl_client_destroy(m_client);
            m_client = nullptr;
        }
        m_clientSocket.reset();

        Render::renderer().reset();
        IPC::Socket2::sock().reset();
        Notification::overlay().reset();
        EventLoop::mgr().reset();
        Desktop::focusState()->rawMonitorFocus(nullptr);
        Desktop::windowState().reset();
        Config::monitorRuleMgr().reset();
        State::monitorPositionController().reset();
        State::monitorLayoutController().reset();
        State::monitorState().reset();
        Animation::mgr().reset();
        Config::animationTree().reset();
        Config::mgr().reset();
        Config::watcher().reset();
        Core::compositor().reset();
        Event::bus().reset();
        m_display.reset();

        Monitor::outputPreviewMgr()        = std::move(m_prevPreviewMgr);
        PROTO::outputManagement            = std::move(m_prevOutputMgmt);
        Render::renderer()                 = std::move(m_prevRenderer);
        IPC::Socket2::sock()               = std::move(m_prevSocket2);
        Notification::overlay()            = std::move(m_prevNotification);
        Desktop::windowState()             = std::move(m_prevWindowState);
        Config::monitorRuleMgr()           = std::move(m_prevMonitorRules);
        State::monitorPositionController() = std::move(m_prevPositionCtrl);
        State::monitorLayoutController()   = std::move(m_prevLayoutCtrl);
        State::monitorState()              = std::move(m_prevMonitorState);
        Animation::mgr()                   = std::move(m_prevAnimations);
        Config::animationTree()            = std::move(m_prevAnimTree);
        Config::mgr()                      = std::move(m_prevConfig);
        Config::watcher()                  = std::move(m_prevWatcher);
        if (Config::mgr())
            CConfigValueBase::flushCaches();
        EventLoop::mgr()   = std::move(m_prevEventLoop);
        Core::compositor() = std::move(m_prevCompositor);
        Event::bus()       = std::move(m_prevBus);

        if (m_hadPrevStateHome)
            ::setenv("XDG_STATE_HOME", m_prevStateHome.c_str(), 1);
        else
            ::unsetenv("XDG_STATE_HOME");
        if (!m_tempStateHome.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(m_tempStateHome, ec);
            m_tempStateHome.clear();
        }
    }

    std::pair<PHLMONITOR, SP<CTxTestOutput>> addTestMonitor(const std::string& name, Vector2D initialRes = {1920, 1080}, unsigned int initialRefreshMhz = 60000,
                                                            Vector2D position = {0, 0}) {
        auto output   = makeShared<CTxTestOutput>(name, m_allocator);
        auto mode1080 = makeMode(initialRes, initialRefreshMhz, true);
        auto mode1440 = makeMode({2560, 1440}, 120000, false);
        output->modes = {mode1080, mode1440};
        output->state->setMode(mode1080);
        output->state->setFormat(DRM_FORMAT_XRGB8888);
        output->state->setMaxBpc(8);
        output->state->setAdaptiveSync(false);
        EXPECT_TRUE(output->swapchain->reconfigure({
            .length  = 3,
            .size    = initialRes,
            .format  = DRM_FORMAT_XRGB8888,
            .scanout = true,
        }));
        output->state->setBuffer(output->swapchain->next(nullptr));
        output->swapchain->rollback();

        auto mon                 = makeShared<CMonitor>(output);
        mon->m_self              = mon;
        mon->m_name              = name;
        mon->m_description       = "Test Display " + name;
        mon->m_shortDescription  = "Test " + name;
        mon->m_enabled           = true;
        mon->m_dpmsStatus        = true;
        mon->m_drmFormat         = DRM_FORMAT_XRGB8888;
        mon->m_currentMode       = mode1080;
        mon->m_refreshRate       = sc<float>(initialRefreshMhz) / 1000.F;
        mon->m_size              = initialRes;
        mon->m_pixelSize         = initialRes;
        mon->m_transformedSize   = initialRes;
        mon->m_position          = position;
        mon->m_scale             = 1.F;
        mon->m_activeMonitorRule = makeRule(name, initialRes, sc<float>(initialRefreshMhz) / 1000.F, 1.F, false, position);

        State::monitorState()->add(mon);
        State::monitorState()->syncActiveMonitors();
        mon->m_activeMonitorRule = makeRule(name, initialRes, sc<float>(initialRefreshMhz) / 1000.F, 1.F, false, position);
        output->m_commitCalls    = 0;
        output->m_testCalls      = 0;

        m_outputs.push_back(output);
        m_monitors.push_back(mon);
        return {mon, output};
    }

    std::unique_ptr<wl_display, decltype(&wl_display_destroy)> m_display{nullptr, wl_display_destroy};
    wl_client*                                                 m_client = nullptr;
    CFileDescriptor                                            m_clientSocket;
    SP<CTxTestAllocator>                                       m_allocator;
    std::vector<SP<CTxTestOutput>>                             m_outputs;
    std::vector<PHLMONITOR>                                    m_monitors;
    std::filesystem::path                                      m_tempStateHome;
    bool                                                       m_hadPrevStateHome = false;
    std::string                                                m_prevStateHome;

  private:
    UP<Core::CCompositor>                  m_prevCompositor;
    UP<EventLoop::CEventLoopManager>       m_prevEventLoop;
    UP<Event::CEventBus>                   m_prevBus;
    UP<Config::IConfigManager>             m_prevConfig;
    UP<Config::CConfigWatcher>             m_prevWatcher;
    UP<Animation::CHyprAnimationManager>   m_prevAnimations;
    UP<Config::CAnimationTreeController>   m_prevAnimTree;
    UP<State::CMonitorStateTracker>        m_prevMonitorState;
    UP<State::CMonitorLayoutController>    m_prevLayoutCtrl;
    UP<State::CMonitorPositionController>  m_prevPositionCtrl;
    UP<Config::CMonitorRuleManager>        m_prevMonitorRules;
    UP<Desktop::CWindowState>              m_prevWindowState;
    UP<Notification::CNotificationOverlay> m_prevNotification;
    UP<IPC::Socket2::CSocket2>             m_prevSocket2;
    UP<Render::IHyprRenderer>              m_prevRenderer;
    UP<COutputManagementProtocol>          m_prevOutputMgmt;
    UP<COutputPreviewManager>              m_prevPreviewMgr;
};

TEST_F(COutputConfigTransactionTest, ValidateRejectsDisablingAllLiveOutputsAndAllowsPartialDisable) {
    addTestMonitor("DP-1", {1920, 1080}, 60000, {0, 0});
    addTestMonitor("HDMI-A-1", {1920, 1080}, 60000, {1920, 0});

    {
        COutputConfigTransaction tx(eOutputConfigSource::PREVIEW);
        tx.stageRuleSet({
            makeRule("DP-1", {1920, 1080}, 60.F, 1.F, true),
            makeRule("HDMI-A-1", {1920, 1080}, 60.F, 1.F, true),
        });
        const auto res = tx.validate();
        EXPECT_FALSE(res.ok);
        EXPECT_NE(res.error.find("at least one display"), std::string::npos);
    }

    {
        COutputConfigTransaction tx(eOutputConfigSource::PREVIEW);
        tx.stageRuleSet({makeRule("", {1920, 1080}, 60.F, 1.F, true)});
        EXPECT_FALSE(tx.validate().ok);
    }

    {
        COutputConfigTransaction tx(eOutputConfigSource::WLR_OUTPUT_MANAGEMENT);
        tx.stageMonitorOverride("DP-1", makeRule("DP-1", {1920, 1080}, 60.F, 1.F, true));
        tx.stageMonitorOverride("HDMI-A-1", makeRule("HDMI-A-1", {1920, 1080}, 60.F, 1.F, true));
        EXPECT_FALSE(tx.validate().ok);
    }

    {
        COutputConfigTransaction tx(eOutputConfigSource::WLR_OUTPUT_MANAGEMENT);
        tx.stageMonitorOverride("DP-1", makeRule("DP-1", {1920, 1080}, 60.F, 1.F, true));
        tx.stageMonitorOverride("HDMI-A-1", makeRule("HDMI-A-1", {1920, 1080}, 60.F, 1.F, false));
        const auto res = tx.validate();
        EXPECT_TRUE(res.ok) << res.error;
    }
}

TEST_F(COutputConfigTransactionTest, ValidateRejectsSelfMirrorAndMirrorCycles) {
    addTestMonitor("DP-1", {1920, 1080}, 60000, {0, 0});
    addTestMonitor("HDMI-A-1", {1920, 1080}, 60000, {1920, 0});
    addTestMonitor("eDP-1", {1920, 1080}, 60000, {3840, 0});

    // Self-mirror by name.
    {
        COutputConfigTransaction tx(eOutputConfigSource::PREVIEW);
        auto                     r = makeRule("DP-1", {1920, 1080}, 60.F);
        r.m_mirrorOf               = "DP-1";
        tx.stageMonitorOverride("DP-1", r);
        const auto res = tx.validate();
        EXPECT_FALSE(res.ok);
        EXPECT_NE(res.error.find("mirror itself"), std::string::npos);
    }

    // 2-monitor mirror cycle: DP-1 -> HDMI-A-1 -> DP-1.
    {
        COutputConfigTransaction tx(eOutputConfigSource::PREVIEW);
        auto                     r1 = makeRule("DP-1", {1920, 1080}, 60.F);
        r1.m_mirrorOf               = "HDMI-A-1";
        auto r2                     = makeRule("HDMI-A-1", {1920, 1080}, 60.F);
        r2.m_mirrorOf               = "DP-1";
        tx.stageRuleSet({r1, r2, makeRule("eDP-1", {1920, 1080}, 60.F)});
        const auto res = tx.validate();
        EXPECT_FALSE(res.ok);
        EXPECT_NE(res.error.find("cycle"), std::string::npos);
    }

    // 3-monitor mirror cycle: DP-1 -> HDMI-A-1 -> eDP-1 -> DP-1.
    {
        COutputConfigTransaction tx(eOutputConfigSource::PREVIEW);
        auto                     r1 = makeRule("DP-1", {1920, 1080}, 60.F);
        r1.m_mirrorOf               = "HDMI-A-1";
        auto r2                     = makeRule("HDMI-A-1", {1920, 1080}, 60.F);
        r2.m_mirrorOf               = "eDP-1";
        auto r3                     = makeRule("eDP-1", {1920, 1080}, 60.F);
        r3.m_mirrorOf               = "DP-1";
        tx.stageRuleSet({r1, r2, r3});
        const auto res = tx.validate();
        EXPECT_FALSE(res.ok);
        EXPECT_NE(res.error.find("cycle"), std::string::npos);
    }

    // Valid non-cyclic mirror passes validation.
    {
        COutputConfigTransaction tx(eOutputConfigSource::PREVIEW);
        auto                     r2 = makeRule("HDMI-A-1", {1920, 1080}, 60.F);
        r2.m_mirrorOf               = "DP-1";
        tx.stageRuleSet({makeRule("DP-1", {1920, 1080}, 60.F), r2, makeRule("eDP-1", {1920, 1080}, 60.F)});
        const auto res = tx.validate();
        EXPECT_TRUE(res.ok) << res.error;
    }
}

TEST_F(COutputConfigTransactionTest, ValidateRejectsInvalidScaleTransformAndDimensions) {
    addTestMonitor("DP-1", {1920, 1080}, 60000, {0, 0});

    // Zero, negative (non-sentinel), NaN, and Inf scales must be rejected.
    for (float badScale : {0.F, -0.5F, -2.F, std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity()}) {
        COutputConfigTransaction tx(eOutputConfigSource::PREVIEW);
        tx.stageMonitorOverride("DP-1", makeRule("DP-1", {1920, 1080}, 60.F, badScale));
        EXPECT_FALSE(tx.validate().ok) << "Expected invalid scale to fail: " << badScale;
    }

    // Auto-scale sentinel (-1.F) and positive scale must pass.
    for (float goodScale : {-1.F, 1.F, 1.5F, 2.F}) {
        COutputConfigTransaction tx(eOutputConfigSource::PREVIEW);
        tx.stageMonitorOverride("DP-1", makeRule("DP-1", {1920, 1080}, 60.F, goodScale));
        EXPECT_TRUE(tx.validate().ok) << "Expected valid scale to pass: " << goodScale;
    }

    // Invalid transform.
    {
        COutputConfigTransaction tx(eOutputConfigSource::PREVIEW);
        auto                     r = makeRule("DP-1", {1920, 1080}, 60.F, 1.F);
        r.m_transform              = sc<wl_output_transform>(8);
        tx.stageMonitorOverride("DP-1", r);
        EXPECT_FALSE(tx.validate().ok);
    }

    // Invalid explicit dimensions.
    for (Vector2D badRes : {Vector2D{0, 1080}, Vector2D{1920, 0}, Vector2D{-100, 1080}, Vector2D{1920, -2}}) {
        COutputConfigTransaction tx(eOutputConfigSource::PREVIEW);
        tx.stageMonitorOverride("DP-1", makeRule("DP-1", badRes, 60.F, 1.F));
        EXPECT_FALSE(tx.validate().ok) << "Expected bad resolution to fail: " << badRes.x << "x" << badRes.y;
    }

    // Special resolution sentinels (preferred, highrr, highres, maxwidth) must pass.
    for (Vector2D sentinelRes : {Vector2D{0, 0}, Vector2D{-1, -1}, Vector2D{-1, -2}, Vector2D{-1, -3}}) {
        COutputConfigTransaction tx(eOutputConfigSource::PREVIEW);
        tx.stageMonitorOverride("DP-1", makeRule("DP-1", sentinelRes, 60.F, 1.F));
        EXPECT_TRUE(tx.validate().ok);
    }
}

TEST_F(COutputConfigTransactionTest, TestOnlyPreservesOutputStateAndSwapchainOnPassAndFail) {
    auto [mon, output]      = addTestMonitor("DP-1", {1920, 1080}, 60000, {0, 0});
    output->m_renderFormats = {
        SDRMFormat{.drmFormat = DRM_FORMAT_XRGB8888, .modifiers = {DRM_FORMAT_MOD_LINEAR}},
        SDRMFormat{.drmFormat = DRM_FORMAT_XRGB2101010, .modifiers = {DRM_FORMAT_MOD_LINEAR}},
    };

    // Consume initial committed state so we verify testMonitorRule() leaves committed == 0 and needsReconfig() == false.
    output->state->consume(output->state->snapshot());
    ASSERT_EQ(output->state->state().committed, 0u);
    ASSERT_FALSE(output->state->needsReconfig());

    const auto origMode     = output->state->state().mode.lock();
    const auto origBuffer   = output->state->state().buffer;
    const auto origFormat   = output->state->state().drmFormat;
    const auto origMaxBpc   = output->state->state().maxBpc;
    const bool origEnabled  = output->state->state().enabled;
    const bool origVrr      = output->state->state().adaptiveSync;
    const auto origSwapOpts = output->swapchain->currentOptions();

    ASSERT_NE(origMode, nullptr);
    ASSERT_NE(origBuffer, nullptr);
    ASSERT_EQ(origSwapOpts.size, (Vector2D{1920, 1080}));
    ASSERT_TRUE(output->swapchain->contains(origBuffer));

    // Case 1: TEST_ONLY passes for a different mode (2560x1440@120, 10-bit, VRR on) without touching live swapchain.
    Vector2D observedLiveSwapchainSize{};
    Vector2D observedTestBufferSize{};
    uint32_t observedTestFormat = DRM_FORMAT_INVALID;
    bool     observedTestVrr    = false;
    output->m_testPredicate     = [&](const CTxTestOutput& out) {
        observedLiveSwapchainSize = out.swapchain->currentOptions().size;
        if (out.state->state().buffer)
            observedTestBufferSize = out.state->state().buffer->size;
        observedTestFormat = out.state->state().drmFormat;
        observedTestVrr    = out.state->state().adaptiveSync;
        return true;
    };

    {
        COutputConfigTransaction tx(eOutputConfigSource::PREVIEW);
        auto                     candidate = makeRule("DP-1", {2560, 1440}, 120.F, 1.F);
        candidate.m_enable10bit            = true;
        candidate.m_vrr                    = 1;
        tx.stageMonitorOverride("DP-1", candidate);

        const auto res = tx.testOnly();
        EXPECT_TRUE(res.ok) << res.error;
        EXPECT_GT(output->m_testCalls, 0);
        EXPECT_EQ(observedLiveSwapchainSize, (Vector2D{1920, 1080}));
        EXPECT_EQ(observedTestBufferSize, (Vector2D{2560, 1440}));
        EXPECT_EQ(observedTestFormat, DRM_FORMAT_XRGB2101010);
        EXPECT_TRUE(observedTestVrr);
    }

    // Verify committed flags, needsReconfig, output state, and live swapchain buffers are bit-identically preserved after pass.
    EXPECT_EQ(output->state->state().committed, 0u);
    EXPECT_FALSE(output->state->needsReconfig());
    EXPECT_EQ(output->state->state().enabled, origEnabled);
    EXPECT_EQ(output->state->state().adaptiveSync, origVrr);
    EXPECT_EQ(output->state->state().mode.lock(), origMode);
    EXPECT_EQ(output->state->state().customMode, nullptr);
    EXPECT_EQ(output->state->state().drmFormat, origFormat);
    EXPECT_EQ(output->state->state().maxBpc, origMaxBpc);
    EXPECT_EQ(output->state->state().buffer, origBuffer);
    EXPECT_TRUE(output->swapchain->contains(origBuffer));
    EXPECT_EQ(output->swapchain->currentOptions().size, origSwapOpts.size);
    EXPECT_EQ(output->swapchain->currentOptions().format, origSwapOpts.format);
    EXPECT_EQ(output->swapchain->currentOptions().length, origSwapOpts.length);
    EXPECT_EQ(output->swapchain->currentOptions().scanout, origSwapOpts.scanout);
    EXPECT_EQ(mon->m_drmFormat, origFormat);

    // Case 2: TEST_ONLY fails for a rejected mode (2560x1440@120).
    output->m_testPredicate = [](const CTxTestOutput&) { return false; };

    {
        COutputConfigTransaction tx(eOutputConfigSource::PREVIEW);
        auto                     candidate = makeRule("DP-1", {2560, 1440}, 120.F, 1.F);
        candidate.m_enable10bit            = true;
        tx.stageMonitorOverride("DP-1", candidate);

        const auto res = tx.testOnly();
        EXPECT_FALSE(res.ok);
    }

    // Verify all output state, committed bits, and live swapchain buffers are preserved identically after failure.
    EXPECT_EQ(output->state->state().committed, 0u);
    EXPECT_FALSE(output->state->needsReconfig());
    EXPECT_EQ(output->state->state().enabled, origEnabled);
    EXPECT_EQ(output->state->state().adaptiveSync, origVrr);
    EXPECT_EQ(output->state->state().mode.lock(), origMode);
    EXPECT_EQ(output->state->state().customMode, nullptr);
    EXPECT_EQ(output->state->state().drmFormat, origFormat);
    EXPECT_EQ(output->state->state().maxBpc, origMaxBpc);
    EXPECT_EQ(output->state->state().buffer, origBuffer);
    EXPECT_TRUE(output->swapchain->contains(origBuffer));
    EXPECT_EQ(output->swapchain->currentOptions().size, origSwapOpts.size);
    EXPECT_EQ(output->swapchain->currentOptions().format, origSwapOpts.format);
    EXPECT_EQ(output->swapchain->currentOptions().length, origSwapOpts.length);
    EXPECT_EQ(output->swapchain->currentOptions().scanout, origSwapOpts.scanout);
    EXPECT_EQ(mon->m_drmFormat, origFormat);

    // Case 3: Soft-only changes (position / transform / scale) skip KMS TEST_ONLY entirely.
    output->m_testCalls     = 0;
    output->m_testPredicate = nullptr;
    {
        COutputConfigTransaction tx(eOutputConfigSource::PREVIEW);
        auto                     softCandidate = makeRule("DP-1", {1920, 1080}, 60.F, 1.5F, false, {320, 180});
        softCandidate.m_transform              = WL_OUTPUT_TRANSFORM_90;
        tx.stageRuleSet({softCandidate});

        const auto res = tx.testOnly();
        EXPECT_TRUE(res.ok) << res.error;
        EXPECT_EQ(output->m_testCalls, 0);
    }
}

TEST_F(COutputConfigTransactionTest, CommitRollsBackCleanlyWhenSecondMonitorFailsToApply) {
    auto [mon1, out1] = addTestMonitor("DP-1", {1920, 1080}, 60000, {0, 0});
    auto [mon2, out2] = addTestMonitor("HDMI-A-1", {1920, 1080}, 60000, {1920, 0});

    Config::monitorRuleMgr()->clear();
    Config::monitorRuleMgr()->allMut().push_back(makeRule("DP-1", {1920, 1080}, 60.F, 1.F, false, {0, 0}));
    Config::monitorRuleMgr()->allMut().push_back(makeRule("HDMI-A-1", {1920, 1080}, 60.F, 1.F, false, {1920, 0}));

    // TEST_ONLY succeeds on both monitors, but commit() fails on HDMI-A-1 for 2560x1440 (while succeeding on rollback to 1920x1080).
    out2->m_commitPredicate = [](const CTxTestOutput& out) {
        const auto mode = out.state->state().mode.lock();
        if (mode && mode->pixelSize == Vector2D{2560, 1440})
            return false;
        return true;
    };

    COutputConfigTransaction tx(eOutputConfigSource::PREVIEW);
    tx.stageRuleSet({
        makeRule("DP-1", {2560, 1440}, 120.F, 1.F, false, {0, 0}),
        makeRule("HDMI-A-1", {2560, 1440}, 120.F, 1.F, false, {2560, 0}),
    });

    SOutputConfigSnapshot outSnap;
    const auto            res = tx.commit(&outSnap, /*strictTest*/ true);
    EXPECT_FALSE(res.ok);
    EXPECT_NE(res.error.find("HDMI-A-1"), std::string::npos);

    // Monitor 1 had committed 2560x1440 before Monitor 2 failed, so rollback must have restored BOTH monitors and manager rules.
    EXPECT_EQ(mon1->m_activeMonitorRule.m_resolution, (Vector2D{1920, 1080}));
    EXPECT_EQ(mon1->m_pixelSize, (Vector2D{1920, 1080}));
    EXPECT_FLOAT_EQ(mon1->m_refreshRate, 60.F);

    EXPECT_EQ(mon2->m_activeMonitorRule.m_resolution, (Vector2D{1920, 1080}));
    EXPECT_EQ(mon2->m_pixelSize, (Vector2D{1920, 1080}));
    EXPECT_FLOAT_EQ(mon2->m_refreshRate, 60.F);

    ASSERT_EQ(Config::monitorRuleMgr()->all().size(), 2u);
    EXPECT_EQ(Config::monitorRuleMgr()->all()[0].m_resolution, (Vector2D{1920, 1080}));
    EXPECT_EQ(Config::monitorRuleMgr()->all()[1].m_resolution, (Vector2D{1920, 1080}));
}

TEST_F(COutputConfigTransactionTest, PreviewManagerRejectsFailingTestOnlyWithoutMutatingRuleManager) {
    auto [mon1, out1] = addTestMonitor("DP-1", {1920, 1080}, 60000, {0, 0});

    Config::monitorRuleMgr()->clear();
    Config::monitorRuleMgr()->allMut().push_back(makeRule("DP-1", {1920, 1080}, 60.F, 1.F, false, {0, 0}));

    // Reject 2560x1440 in atomic TEST_ONLY.
    out1->m_testPredicate = [](const CTxTestOutput& out) {
        const auto mode = out.state->state().mode.lock() ? out.state->state().mode.lock() : out.state->state().customMode;
        return !mode || mode->pixelSize != Vector2D{2560, 1440};
    };

    COutputPreviewManager previewMgr;
    const auto            badRes = previewMgr.beginPreview({makeRule("DP-1", {2560, 1440}, 120.F, 1.F, false, {0, 0})}, 5000ms);
    EXPECT_FALSE(badRes.ok);
    EXPECT_FALSE(previewMgr.hasActivePreview());
    EXPECT_EQ(out1->m_commitCalls, 0);
    ASSERT_EQ(Config::monitorRuleMgr()->all().size(), 1u);
    EXPECT_EQ(Config::monitorRuleMgr()->all()[0].m_resolution, (Vector2D{1920, 1080}));

    // Allow 2560x1440, begin preview, then cancel and verify transaction rollback restores 1920x1080.
    out1->m_testPredicate = nullptr;
    const auto okRes      = previewMgr.beginPreview({makeRule("DP-1", {2560, 1440}, 120.F, 1.F, false, {0, 0})}, 5000ms);
    ASSERT_TRUE(okRes.ok) << okRes.error;
    EXPECT_TRUE(previewMgr.hasActivePreview());
    EXPECT_EQ(mon1->m_pixelSize, (Vector2D{2560, 1440}));
    EXPECT_EQ(Config::monitorRuleMgr()->all()[0].m_resolution, (Vector2D{2560, 1440}));

    ASSERT_TRUE(previewMgr.cancelPreview(okRes.id));
    EXPECT_FALSE(previewMgr.hasActivePreview());
    EXPECT_EQ(mon1->m_pixelSize, (Vector2D{1920, 1080}));
    EXPECT_EQ(Config::monitorRuleMgr()->all()[0].m_resolution, (Vector2D{1920, 1080}));
}

TEST_F(COutputConfigTransactionTest, OutputManagementDoubleBuffersDisableHeadAndValidatesTestAndApply) {
    auto [mon1, out1] = addTestMonitor("DP-1", {1920, 1080}, 60000, {0, 0});
    auto [mon2, out2] = addTestMonitor("HDMI-A-1", {1920, 1080}, 60000, {1920, 0});

    Config::monitorRuleMgr()->clear();
    Config::monitorRuleMgr()->allMut().push_back(makeRule("DP-1", {1920, 1080}, 60.F, 1.F, false, {0, 0}));
    Config::monitorRuleMgr()->allMut().push_back(makeRule("HDMI-A-1", {1920, 1080}, 60.F, 1.F, false, {1920, 0}));
    Config::monitorRuleMgr()->cancelScheduledReload();

    PROTO::outputManagement->bindManager(m_client, nullptr, 4, 1);
    ASSERT_EQ(PROTO::outputManagement->managers().size(), 1u);
    auto manager = PROTO::outputManagement->managers().front();

    auto cfgRes = makeShared<CZwlrOutputConfigurationV1>(m_client, 4, 2);
    auto cfg    = makeShared<COutputConfiguration>(cfgRes, manager);
    ASSERT_TRUE(cfg->good());

    // Calling disableHead must NOT mutate m_monitorStates or schedule reload before apply().
    EXPECT_TRUE(cfg->disableHead(mon1));
    EXPECT_EQ(cfg->disabledHeads().size(), 1u);
    EXPECT_TRUE(manager->m_monitorStates.empty());
    EXPECT_FALSE(Config::monitorRuleMgr()->reloadScheduled());

    // Disabling BOTH monitors must fail test() (real validation, not a stub returning true!).
    EXPECT_TRUE(cfg->disableHead(mon2));
    EXPECT_FALSE(cfg->applyTestConfiguration(true));
    EXPECT_TRUE(manager->m_monitorStates.empty());
    EXPECT_FALSE(Config::monitorRuleMgr()->reloadScheduled());

    // Applying an all-disabled configuration on a fresh config must fail and leave m_monitorStates untouched.
    uint32_t nextId = 3;
    {
        auto cfgAllOffRes = makeShared<CZwlrOutputConfigurationV1>(m_client, 4, nextId++);
        auto cfgAllOff    = makeShared<COutputConfiguration>(cfgAllOffRes, manager);
        ASSERT_TRUE(cfgAllOff->good());
        EXPECT_TRUE(cfgAllOff->disableHead(mon1));
        EXPECT_TRUE(cfgAllOff->disableHead(mon2));
        EXPECT_FALSE(cfgAllOff->applyTestConfiguration(false));
        EXPECT_TRUE(manager->m_monitorStates.empty());
    }

    auto makeCustomModeCfg = [&](Vector2D res, uint32_t refreshMhz) {
        auto cfgRes  = makeShared<CZwlrOutputConfigurationV1>(m_client, 4, nextId++);
        auto c       = makeShared<COutputConfiguration>(cfgRes, manager);
        auto headRes = makeShared<CZwlrOutputConfigurationHeadV1>(m_client, 4, nextId++);
        auto head    = makeShared<COutputConfigurationHead>(headRes, mon1);
        EXPECT_TRUE(c->good());
        EXPECT_TRUE(head->good());
        head->m_state.committedProperties |= OUTPUT_HEAD_COMMITTED_CUSTOM_MODE;
        head->m_state.customMode = {res, refreshMhz};
        EXPECT_TRUE(c->addEnabledHead(head));
        return std::pair{c, head};
    };

    // Now test a configuration that enables DP-1 with a rejected custom mode.
    out1->m_testPredicate = [](const CTxTestOutput& out) {
        const auto mode = out.state->state().mode.lock() ? out.state->state().mode.lock() : out.state->state().customMode;
        return !mode || mode->pixelSize != Vector2D{3840, 2160};
    };

    {
        auto [cfgBadTest, hBadTest] = makeCustomModeCfg({3840, 2160}, 120000);
        EXPECT_FALSE(cfgBadTest->applyTestConfiguration(true));
        auto [cfgBadApply, hBadApply] = makeCustomModeCfg({3840, 2160}, 120000);
        EXPECT_FALSE(cfgBadApply->applyTestConfiguration(false));
        EXPECT_TRUE(manager->m_monitorStates.empty());
    }

    // Now configure a valid mode (2560x1440@120) on DP-1 where commit() fails on DP-1: m_monitorStates must roll back cleanly.
    out1->m_testPredicate = nullptr;
    {
        auto [cfgGoodTest, hGoodTest] = makeCustomModeCfg({2560, 1440}, 120000);
        EXPECT_TRUE(cfgGoodTest->applyTestConfiguration(true));
        EXPECT_TRUE(manager->m_monitorStates.empty());
    }

    out1->m_commitPredicate = [](const CTxTestOutput& out) {
        const auto mode = out.state->state().mode.lock() ? out.state->state().mode.lock() : out.state->state().customMode;
        return !mode || mode->pixelSize != Vector2D{2560, 1440};
    };
    {
        auto [cfgCommitFail, hCommitFail] = makeCustomModeCfg({2560, 1440}, 120000);
        EXPECT_FALSE(cfgCommitFail->applyTestConfiguration(false));
        EXPECT_TRUE(manager->m_monitorStates.empty());
        EXPECT_EQ(mon1->m_pixelSize, (Vector2D{1920, 1080}));
    }

    // When commit() succeeds, m_monitorStates is updated and the monitor switches to 2560x1440@120.
    out1->m_commitPredicate = nullptr;
    {
        auto [cfgCommitOk, hCommitOk] = makeCustomModeCfg({2560, 1440}, 120000);
        EXPECT_TRUE(cfgCommitOk->applyTestConfiguration(false));
        ASSERT_TRUE(manager->m_monitorStates.contains("DP-1"));
        EXPECT_TRUE(manager->m_monitorStates.at("DP-1").enabled);
        EXPECT_EQ(manager->m_monitorStates.at("DP-1").resolution, (Vector2D{2560, 1440}));
        EXPECT_EQ(mon1->m_pixelSize, (Vector2D{2560, 1440}));
    }
}

TEST_F(COutputConfigTransactionTest, PreviewConfirmClearsStaleWlrOverridesAndRollbackRestores) {
    auto [mon1, out1] = addTestMonitor("DP-1", {1920, 1080}, 60000, {0, 0});
    auto [mon2, out2] = addTestMonitor("HDMI-A-1", {1920, 1080}, 60000, {1920, 0});

    Config::monitorRuleMgr()->clear();
    Config::monitorRuleMgr()->allMut().push_back(makeRule("DP-1", {1920, 1080}, 60.F, 1.F, false, {0, 0}));
    Config::monitorRuleMgr()->allMut().push_back(makeRule("HDMI-A-1", {1920, 1080}, 60.F, 1.F, false, {1920, 0}));

    // Bind a wlr output manager and apply a 2560x1440@120 override on DP-1.
    PROTO::outputManagement->bindManager(m_client, nullptr, 4, 1);
    ASSERT_EQ(PROTO::outputManagement->managers().size(), 1u);
    auto manager1 = PROTO::outputManagement->managers().front();

    {
        auto cfgRes  = makeShared<CZwlrOutputConfigurationV1>(m_client, 4, 2);
        auto cfg     = makeShared<COutputConfiguration>(cfgRes, manager1);
        auto headRes = makeShared<CZwlrOutputConfigurationHeadV1>(m_client, 4, 3);
        auto head    = makeShared<COutputConfigurationHead>(headRes, mon1);
        ASSERT_TRUE(cfg->good());
        ASSERT_TRUE(head->good());
        head->m_state.committedProperties |= OUTPUT_HEAD_COMMITTED_CUSTOM_MODE;
        head->m_state.customMode = {{2560, 1440}, 120000};
        ASSERT_TRUE(cfg->addEnabledHead(head));
        ASSERT_TRUE(cfg->applyTestConfiguration(false));
    }
    ASSERT_TRUE(manager1->m_monitorStates.contains("DP-1"));
    ASSERT_EQ(mon1->m_pixelSize, (Vector2D{2560, 1440}));

    // Preview back to 1920x1080@60, then bind a second manager during preview and cancel: rollback must restore manager1 and clear manager2.
    COutputPreviewManager previewMgr;
    const auto            cancelPreview = previewMgr.beginPreview({makeRule("DP-1", {1920, 1080}, 60.F, 1.F, false, {0, 0})}, 5000ms);
    ASSERT_TRUE(cancelPreview.ok) << cancelPreview.error;
    EXPECT_FALSE(manager1->m_monitorStates.contains("DP-1"));
    EXPECT_EQ(mon1->m_pixelSize, (Vector2D{1920, 1080}));

    PROTO::outputManagement->bindManager(m_client, nullptr, 4, 4);
    ASSERT_EQ(PROTO::outputManagement->managers().size(), 2u);
    auto manager2                         = PROTO::outputManagement->managers().back();
    manager2->m_monitorStates["HDMI-A-1"] = SWlrManagerSavedOutputState{
        .committedProperties = OUTPUT_HEAD_COMMITTED_CUSTOM_MODE,
        .resolution          = {2560, 1440},
        .refresh             = 120000,
        .enabled             = true,
    };

    ASSERT_TRUE(previewMgr.cancelPreview(cancelPreview.id));
    EXPECT_TRUE(manager1->m_monitorStates.contains("DP-1"));
    EXPECT_EQ(manager1->m_monitorStates.at("DP-1").resolution, (Vector2D{2560, 1440}));
    EXPECT_TRUE(manager2->m_monitorStates.empty());
    EXPECT_EQ(mon1->m_pixelSize, (Vector2D{2560, 1440}));

    // Now begin preview to 1920x1080@60 and confirm: stale wlr override must remain cleared across ensureMonitorStatus().
    const auto confirmPreview = previewMgr.beginPreview({makeRule("DP-1", {1920, 1080}, 60.F, 1.F, false, {0, 0})}, 5000ms);
    ASSERT_TRUE(confirmPreview.ok) << confirmPreview.error;
    EXPECT_FALSE(manager1->m_monitorStates.contains("DP-1"));
    ASSERT_TRUE(previewMgr.confirmPreview(confirmPreview.id));

    Config::monitorRuleMgr()->ensureMonitorStatus();
    EXPECT_FALSE(manager1->m_monitorStates.contains("DP-1"));
    EXPECT_EQ(mon1->m_pixelSize, (Vector2D{1920, 1080}));
    EXPECT_EQ(mon1->m_activeMonitorRule.m_resolution, (Vector2D{1920, 1080}));

    // DPMS guard: disabling the only DPMS-on monitor while the other monitor is DPMS-off must be rejected.
    mon2->m_dpmsStatus     = false;
    const auto dpmsBlocked = previewMgr.beginPreview(
        {
            makeRule("DP-1", {1920, 1080}, 60.F, 1.F, true, {0, 0}),
            makeRule("HDMI-A-1", {1920, 1080}, 60.F, 1.F, false, {1920, 0}),
        },
        5000ms);
    EXPECT_FALSE(dpmsBlocked.ok);
    EXPECT_FALSE(previewMgr.active());
}

TEST_F(COutputConfigTransactionTest, OutputManagementPostsProtocolErrorsForDuplicateHeadAndReuse) {
    auto [mon1, out1] = addTestMonitor("DP-1", {1920, 1080}, 60000, {0, 0});
    auto [mon2, out2] = addTestMonitor("HDMI-A-1", {1920, 1080}, 60000, {1920, 0});

    Config::monitorRuleMgr()->clear();
    Config::monitorRuleMgr()->allMut().push_back(makeRule("DP-1", {1920, 1080}, 60.F, 1.F, false, {0, 0}));
    Config::monitorRuleMgr()->allMut().push_back(makeRule("HDMI-A-1", {1920, 1080}, 60.F, 1.F, false, {1920, 0}));

    auto makeFreshClient = [&]() -> std::pair<wl_client*, CFileDescriptor> {
        std::array<int, 2> sockets = {-1, -1};
        EXPECT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets.data()), 0);
        CFileDescriptor server{sockets[0]};
        CFileDescriptor peer{sockets[1]};
        wl_client*      cl = wl_client_create(m_display.get(), server.get());
        EXPECT_NE(cl, nullptr);
        server.take();
        return {cl, std::move(peer)};
    };

    // 1. enable_head followed by disable_head on the same monitor must post ALREADY_CONFIGURED_HEAD.
    {
        auto [cl, peer] = makeFreshClient();
        PROTO::outputManagement->bindManager(cl, nullptr, 4, 1);
        auto               mgr = PROTO::outputManagement->managers().back();

        constexpr uint32_t CFG_ID = 2;
        auto               cfgRes = makeShared<CZwlrOutputConfigurationV1>(cl, 4, CFG_ID);
        auto               cfg    = makeShared<COutputConfiguration>(cfgRes, mgr);
        auto               hRes   = makeShared<CZwlrOutputConfigurationHeadV1>(cl, 4, 3);
        auto               head   = makeShared<COutputConfigurationHead>(hRes, mon1);
        ASSERT_TRUE(cfg->good());
        ASSERT_TRUE(head->good());

        EXPECT_TRUE(cfg->addEnabledHead(head));
        EXPECT_FALSE(cfg->disableHead(mon1));

        wl_display_flush_clients(m_display.get());
        EXPECT_TRUE(hasDisplayError(readWire(peer.get()), CFG_ID, ZWLR_OUTPUT_CONFIGURATION_V1_ERROR_ALREADY_CONFIGURED_HEAD));
        wl_client_destroy(cl);
    }

    // 2. Duplicate disable_head on the same monitor must also post ALREADY_CONFIGURED_HEAD.
    {
        auto [cl, peer] = makeFreshClient();
        PROTO::outputManagement->bindManager(cl, nullptr, 4, 1);
        auto               mgr = PROTO::outputManagement->managers().back();

        constexpr uint32_t CFG_ID = 2;
        auto               cfgRes = makeShared<CZwlrOutputConfigurationV1>(cl, 4, CFG_ID);
        auto               cfg    = makeShared<COutputConfiguration>(cfgRes, mgr);
        ASSERT_TRUE(cfg->good());

        EXPECT_TRUE(cfg->disableHead(mon1));
        EXPECT_FALSE(cfg->disableHead(mon1));

        wl_display_flush_clients(m_display.get());
        EXPECT_TRUE(hasDisplayError(readWire(peer.get()), CFG_ID, ZWLR_OUTPUT_CONFIGURATION_V1_ERROR_ALREADY_CONFIGURED_HEAD));
        wl_client_destroy(cl);
    }

    // 3. Second test()/apply() on the same COutputConfiguration must post ALREADY_USED.
    {
        auto [cl, peer] = makeFreshClient();
        PROTO::outputManagement->bindManager(cl, nullptr, 4, 1);
        auto               mgr = PROTO::outputManagement->managers().back();

        constexpr uint32_t CFG_ID = 2;
        auto               cfgRes = makeShared<CZwlrOutputConfigurationV1>(cl, 4, CFG_ID);
        auto               cfg    = makeShared<COutputConfiguration>(cfgRes, mgr);
        auto               hRes   = makeShared<CZwlrOutputConfigurationHeadV1>(cl, 4, 3);
        auto               head   = makeShared<COutputConfigurationHead>(hRes, mon1);
        ASSERT_TRUE(cfg->good());
        ASSERT_TRUE(head->good());
        ASSERT_TRUE(cfg->addEnabledHead(head));

        EXPECT_TRUE(cfg->applyTestConfiguration(true));
        EXPECT_FALSE(cfg->applyTestConfiguration(false));

        wl_display_flush_clients(m_display.get());
        EXPECT_TRUE(hasDisplayError(readWire(peer.get()), CFG_ID, ZWLR_OUTPUT_CONFIGURATION_V1_ERROR_ALREADY_USED));
        wl_client_destroy(cl);
    }
}

TEST_F(COutputConfigTransactionTest, ConfirmPersistsShortDescriptionHandlesDuplicatesAndFailsClosedOnMalformedFile) {
    auto [mon1, out1]        = addTestMonitor("eDP-1", {1920, 1080}, 60000, {0, 0});
    auto [mon2, out2]        = addTestMonitor("DP-1", {1920, 1080}, 60000, {1920, 0});
    mon1->m_shortDescription = "BOE 0x07A8";
    mon1->m_description      = "BOE 0x07A8 (eDP-1)";
    mon2->m_shortDescription = "Dell U2723QE";
    mon2->m_description      = "Dell U2723QE (DP-1)";

    Config::monitorRuleMgr()->clear();
    Config::monitorRuleMgr()->allMut().push_back(makeRule("eDP-1", {1920, 1080}, 60.F, 1.F, false, {0, 0}));
    Config::monitorRuleMgr()->allMut().push_back(makeRule("DP-1", {1920, 1080}, 60.F, 1.F, false, {1920, 0}));

    COutputPreviewManager previewMgr;
    const auto            p1 = previewMgr.beginPreview({makeRule("DP-1", {2560, 1440}, 120.F, 1.F, false, {1920, 0})}, 5000ms);
    ASSERT_TRUE(p1.ok) << p1.error;
    ASSERT_TRUE(previewMgr.confirmPreview(p1.id));

    const auto displaysPath = m_tempStateHome / "lerp" / "displays.json";
    ASSERT_TRUE(std::filesystem::exists(displaysPath));
    {
        std::ifstream in(displaysPath);
        std::string   body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        // Must persist m_shortDescription (without connector suffix) so LuaMonitor matches 1:1.
        EXPECT_NE(body.find("desc:BOE 0x07A8"), std::string::npos);
        EXPECT_NE(body.find("desc:Dell U2723QE"), std::string::npos);
        EXPECT_EQ(body.find("(eDP-1)"), std::string::npos);
    }

    // Identical short descriptions must fall back to unique connector names.
    mon2->m_shortDescription = "BOE 0x07A8";
    const auto p2            = previewMgr.beginPreview({makeRule("DP-1", {1920, 1080}, 60.F, 1.F, false, {1920, 0})}, 5000ms);
    ASSERT_TRUE(p2.ok) << p2.error;
    ASSERT_TRUE(previewMgr.confirmPreview(p2.id));
    {
        std::ifstream in(displaysPath);
        std::string   body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        EXPECT_NE(body.find("\"DP-1|eDP-1\""), std::string::npos);
    }

    // Malformed existing displays.json must cause confirmPreview() to fail closed AND keep rollback armed.
    {
        std::ofstream bad(displaysPath, std::ios::trunc);
        bad << "{broken json";
    }
    const auto p3 = previewMgr.beginPreview({makeRule("DP-1", {2560, 1440}, 120.F, 1.F, false, {1920, 0})}, 5000ms);
    ASSERT_TRUE(p3.ok) << p3.error;
    std::string confirmErr;
    EXPECT_FALSE(previewMgr.confirmPreview(p3.id, &confirmErr));
    EXPECT_NE(confirmErr.find("malformed"), std::string::npos);
    EXPECT_TRUE(previewMgr.hasActivePreview());
    EXPECT_TRUE(previewMgr.cancelPreview(p3.id));
    {
        std::ifstream in(displaysPath);
        std::string   body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        EXPECT_EQ(body, "{broken json");
    }

    // Non-numeric _version and non-object topologies must also fail closed with explicit errors.
    for (const std::pair<std::string, std::string>& badCase : {
             std::pair<std::string, std::string>{R"({"_version":"2","topologies":{}})", "_version"},
             std::pair<std::string, std::string>{R"({"_version":1,"topologies":["corrupt"]})", "topologies"},
         }) {
        {
            std::ofstream bad(displaysPath, std::ios::trunc);
            bad << badCase.first;
        }
        const auto p = previewMgr.beginPreview({makeRule("DP-1", {2560, 1440}, 120.F, 1.F, false, {1920, 0})}, 5000ms);
        ASSERT_TRUE(p.ok) << p.error;
        confirmErr.clear();
        EXPECT_FALSE(previewMgr.confirmPreview(p.id, &confirmErr));
        EXPECT_NE(confirmErr.find(badCase.second), std::string::npos) << confirmErr;
        EXPECT_TRUE(previewMgr.hasActivePreview());
        EXPECT_TRUE(previewMgr.cancelPreview(p.id));
        std::ifstream in(displaysPath);
        std::string   body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        EXPECT_EQ(body, badCase.first);
    }

    confirmErr.clear();
    EXPECT_FALSE(previewMgr.confirmPreview(999999, &confirmErr));
    EXPECT_NE(confirmErr.find("unknown"), std::string::npos);
}
