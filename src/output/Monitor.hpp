#pragma once

#include "../defines.hpp"
#include <stack>
#include <vector>
#include "../SharedDefs.hpp"
#include "../helpers/MiscFunctions.hpp"
#include "../helpers/WLClasses.hpp"
#include <array>
#include <span>
#include "../helpers/AnimatedVariable.hpp"
#include "../helpers/CMType.hpp"
#include "IMonitorArrangeable.hpp"
#include "IMonitorQueryable.hpp"
#include "MonitorTypes.hpp"

#include <xf86drmMode.h>
#include "MonitorZoomController.hpp"
#include "../render/Texture.hpp"
#include "../render/Framebuffer.hpp"
#include "MonitorResources.hpp"
#include "../helpers/time/Timer.hpp"
#include "../helpers/math/Math.hpp"
#include "../desktop/reserved/ReservedArea.hpp"
#include <optional>
#include "../helpers/cm/ColorManagement.hpp"
#include "../helpers/signal/Signal.hpp"
#include "DamageRing.hpp"
#include <aquamarine/output/Output.hpp>
#include <aquamarine/allocator/Swapchain.hpp>
#include <hyprutils/os/FileDescriptor.hpp>
#include <sys/types.h>

#include "../helpers/TransferFunction.hpp"
#include "../config/shared/monitor/MonitorRule.hpp"

class CSyncTimeline;
class CWLCallbackResource;
class IHLBuffer;
namespace EventLoop {
    class CEventLoopTimer;
}

namespace Monitor {
    class CMonitorResources;
    class CMonitorFrameScheduler;
    class COutputCommitCoordinator;
    class CMonitorWindowTransaction;
    class CMonitor;

    bool isScanoutFormatModifierSupported(std::span<const Aquamarine::SDRMFormat> formats, uint32_t drmFormat, uint64_t modifier);

    struct SScanoutPlaneBoxesInput {
        Vector2D            bufferSize;
        int                 bufferScale       = 1;
        wl_output_transform surfaceTransform  = WL_OUTPUT_TRANSFORM_NORMAL;
        bool                hasViewportSource = false;
        CBox                viewportSource;
        CBox                logicalDstBox;
        Vector2D            monitorLogicalSize;
        Vector2D            monitorPixelSize;
        wl_output_transform monitorTransform = WL_OUTPUT_TRANSFORM_NORMAL;
        float               monitorScale     = 1.F;
    };

    struct SScanoutPlaneBoxes {
        CBox srcBox;
        CBox dstBox;
        bool custom = false;
    };

    std::optional<SScanoutPlaneBoxes> computeScanoutPlaneBoxes(const SScanoutPlaneBoxesInput& in);

#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
    struct SOverlayEligibilityInput {
        bool configEnabled       = false;
        bool hasOverlayPlanes    = false;
        bool monitorEnabled      = true;
        bool dpmsOn              = true;
        bool isMirror            = false;
        bool hasMirrors          = false;
        bool directScanoutActive = false;
        bool sessionLocked       = false;
        bool overviewActive      = false;
        bool outputCaptured      = false;
        bool multiGpu            = false;
        bool softwareCursor      = false;
        bool screenShaderActive  = false;
        bool hasRoundedCorners   = false;
        bool occluded            = false;
        bool hasEffectsOrBlur    = false;
        bool hasPopups           = false;
        bool opaque              = true;
        bool isDmaBuf            = true;
        bool formatSupported     = true;
        bool transformMatches    = true;
        bool colorManagementOk   = true;
        bool insideMonitorBounds = true;
    };

    bool isOverlayCandidateEligible(const SOverlayEligibilityInput& in);
    bool selectOverlayCandidate(CMonitor& monitor);
#endif

    enum eMonitorDirty : uint32_t {
        MONITOR_DIRTY_NONE     = 0,
        MONITOR_DIRTY_LAYERS   = 1 << 0,
        MONITOR_DIRTY_WORKAREA = 1 << 1,
        MONITOR_DIRTY_LAYOUT   = 1 << 2,
    };

    enum eWorkspaceChangeProps : uint8_t {
        WORKSPACE_CHANGE_UNKNOWN             = 0,
        WORKSPACE_CHANGE_INTERNAL            = 1 << 0,
        WORKSPACE_CHANGE_NO_MOUSE_MOVE       = 1 << 1,
        WORKSPACE_CHANGE_NO_FOCUS            = 1 << 2,
        WORKSPACE_CHANGE_WINDOW_FOCUS_CHANGE = 1 << 3,
    };

    class CMonitorState {
      public:
        CMonitorState(CMonitor* owner);
        ~CMonitorState() = default;

        bool commit();
        bool test();
        bool updateSwapchain();
        void applyModeWithSwapchain(const SP<Aquamarine::SOutputMode>& mode);
        void applyCustomModeWithSwapchain(const SP<Aquamarine::SOutputMode>& mode);

      private:
        void      ensureBufferPresent();

        CMonitor* m_owner = nullptr;
    };

    class CMonitor : public IMonitorQueryable, public IMonitorArrangeable {
      public:
        CMonitor(SP<Aquamarine::IOutput> output);
        virtual ~CMonitor() override;

        Vector2D                       m_position         = Vector2D(-1, -1); // means unset
        Vector2D                       m_xwaylandPosition = Vector2D(-1, -1); // means unset
        Config::eAutoDirs              m_autoDir          = Config::DIR_AUTO_NONE;
        Vector2D                       m_size             = Vector2D(0, 0);
        Vector2D                       m_pixelSize        = Vector2D(0, 0);
        Vector2D                       m_transformedSize  = Vector2D(0, 0);

        MONITORID                      m_id                     = MONITOR_INVALID;
        PHLWORKSPACE                   m_activeWorkspace        = nullptr;
        PHLWORKSPACE                   m_activeSpecialWorkspace = nullptr;
        float                          m_setScale               = 1; // scale set by cfg
        float                          m_scale                  = 1; // real scale

        std::string                    m_name             = "";
        std::string                    m_description      = "";
        std::string                    m_shortDescription = "";

        drmModeModeInfo                m_customDrmMode = {};

        Desktop::CReservedArea         m_reservedArea;

        CMonitorState                  m_state;
        CDamageRing                    m_damage;

        SP<Aquamarine::IOutput>        m_output;
        float                          m_refreshRate     = 60; // Hz
        int                            m_forceFullFrames = 0;
        bool                           m_scheduledRecalc = false;
        uint32_t                       m_dirtyFlags      = MONITOR_DIRTY_NONE;
        wl_output_transform            m_transform       = WL_OUTPUT_TRANSFORM_NORMAL;
        float                          m_xwaylandScale   = 1.f;

        std::optional<Vector2D>        m_forceSize;
        SP<Aquamarine::SOutputMode>    m_currentMode;
        SP<Aquamarine::CSwapchain>     m_cursorSwapchain;
        uint32_t                       m_drmFormat     = DRM_FORMAT_INVALID;
        uint32_t                       m_prevDrmFormat = DRM_FORMAT_INVALID;

        CMonitorZoomController         m_zoomController;

        bool                           m_dpmsStatus       = true;
        bool                           m_vrrActive        = false; // this can be TRUE even if VRR is not active in the case that this display does not support it.
        bool                           m_enabled10bit     = false; // as above, this can be TRUE even if 10 bit failed.
        NCMType::eCMType               m_cmType           = NCMType::CM_SRGB;
        NTransferFunction::eTF         m_sdrEotf          = NTransferFunction::TF_DEFAULT;
        float                          m_sdrSaturation    = 1.0f;
        float                          m_sdrBrightness    = 1.0f;
        float                          m_sdrMinLuminance  = 0.2f;
        int                            m_sdrMaxLuminance  = 80;
        bool                           m_createdByUser    = false;
        bool                           m_isUnsafeFallback = false;

        SP<EventLoop::CEventLoopTimer> m_dpmsRetryTimer;

        bool                           m_pendingFrame    = false; // if we schedule a frame during rendering, reschedule it after
        bool                           m_renderingActive = false;

        bool                           m_ratsScheduled = false;
        CTimer                         m_lastPresentationTimer;
        Time::steady_tp                m_lastPresentTime{};
        Time::steady_tp                m_lastNoDamageFrameSent{};
        SP<EventLoop::CEventLoopTimer> m_noDamageFrameTimer;
        std::chrono::nanoseconds       m_refreshInterval{0};
        bool                           m_hasPresentTime = false;

        bool                           m_isBeingLeased = false;

        Config::CMonitorRule           m_activeMonitorRule;

        SP<Render::ITexture>           m_splash;
        SP<Render::ITexture>           m_background;

        // explicit sync
        Hyprutils::OS::CFileDescriptor       m_inFence; // TODO: remove when aq uses CFileDescriptor

        PHLMONITORREF                        m_self;

        UP<CMonitorFrameScheduler>           m_frameScheduler;
        bool                                 m_deferFrameCallbacks = false;
        std::vector<SP<CWLCallbackResource>> m_deferredFrameCallbacks;
        void                                 flushDeferredFrameCallbacks(const Time::steady_tp& when);
        UP<COutputCommitCoordinator>         m_commitCoordinator;
        UP<CMonitorWindowTransaction>        m_windowTransaction;

        // mirroring
        PHLMONITORREF              m_mirrorOf;
        std::vector<PHLMONITORREF> m_mirrors;

        // ctm
        Mat3x3 m_ctm        = Mat3x3::identity();
        bool   m_ctmUpdated = false;

        // for tearing
        PHLWINDOWREF m_solitaryClient;

        // for direct scanout
        static constexpr uint32_t SCANOUT_FEEDBACK_DEBOUNCE_FRAMES = 15;
        PHLWINDOWREF              m_lastScanout;
        WP<CWLSurfaceResource>    m_scanoutCandidateSurface;
        WP<CWLSurfaceResource>    m_scanoutFeedbackSurface;
        WP<CWLSurfaceResource>    m_pipelinedScanoutSurface;
        uint32_t                  m_scanoutCandidateFrames   = 0;
        uint32_t                  m_scanoutMissFrames        = 0;
        bool                      m_directScanoutIsActive    = false; // for cleanup logic. m_lastScanout.expired() can become true before the DS cleanup if client crashes/exits while DS is active.
        bool                      m_scanoutNeedsCursorUpdate = false;

        // hyprlerp: VRR repaint driver timestamp & failed direct-scanout TEST_ONLY cache
        Time::steady_tp m_vrrLastDriverCommit;
        struct SFailedScanoutKey {
            WP<CWLSurfaceResource> surface;
            uint32_t               format   = 0;
            uint64_t               modifier = 0;
            Vector2D               size;
            CBox                   srcBox;
            CBox                   dstBox;
            bool                   tearing = false;

            bool                   matches(const SP<CWLSurfaceResource>& surf, uint32_t fmt, uint64_t mod, const Vector2D& sz, bool tear, const CBox& src = {},
                                           const CBox& dst = {}) const {
                return surface.lock() == surf && format == fmt && modifier == mod && size == sz && tearing == tear && srcBox == src && dstBox == dst;
            }
        };
        std::optional<SFailedScanoutKey> m_failedScanout;

#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
        WP<CWLSurfaceResource>         m_activeOverlaySurface;
        WP<IHLBuffer>                  m_pendingOverlayBuffer;
        std::optional<CBox>            m_activeOverlayBox;
        Hyprutils::OS::CFileDescriptor m_overlayInFence;
        bool                           isActiveOverlaySurface(const SP<CWLSurfaceResource>& surface) const;
        bool                           hasActiveOverlay() const;
        void                           clearActiveOverlay(bool damagePrimary = true);
        WP<IHLBuffer>                  takePendingOverlayBuffer();
#endif

        // for special fade/blur
        PHLANIMVAR<float> m_specialFade;
        PHLANIMVAR<float> m_specialDim;
        PHLANIMVAR<float> m_specialBlur;

        // for dpms off anim
        PHLANIMVAR<float> m_dpmsBlackOpacity;
        bool              m_pendingDpmsAnimation        = false;
        int               m_pendingDpmsAnimationCounter = 0;

        PHLANIMVAR<float> m_cursorZoom;

        // for fading in the wallpaper because it doesn't happen instantly (it's loaded async)
        PHLANIMVAR<float> m_backgroundOpacity;

        // for initial zoom anim
        PHLANIMVAR<float> m_zoomAnimProgress;
        CTimer            m_newMonitorAnimTimer;
        int               m_zoomAnimFrameCounter       = 0;
        bool              m_deferInitialCommit         = false;
        bool              m_pendingInitialCursorUpdate = false;

        struct {
            bool canTear         = false;
            bool nextRenderTorn  = false;
            bool activelyTearing = false;

            bool busy                    = false;
            bool frameScheduledWhileBusy = false;
        } m_tearingState;

        struct {
            CSignalT<>                commit;
            CSignalT<>                destroy;
            CSignalT<>                connect;
            CSignalT<>                disconnect;
            CSignalT<>                dpmsChanged;
            CSignalT<>                modeChanged;
            CSignalT<>                imageDescriptionChanged;
            CSignalT<Time::steady_tp> presented;
        } m_events;

        std::array<std::vector<PHLLSREF>, 4> m_layerSurfaceLayers;

        // keep in sync with socket1 output
        enum eDSBlockReason : uint16_t {
            DS_OK = 0,

            DS_BLOCK_UNKNOWN         = (1 << 0),
            DS_BLOCK_USER            = (1 << 1),
            DS_BLOCK_WINDOWED        = (1 << 2),
            DS_BLOCK_CONTENT         = (1 << 3),
            DS_BLOCK_MIRROR          = (1 << 4),
            DS_BLOCK_RECORD          = (1 << 5),
            DS_BLOCK_SW              = (1 << 6),
            DS_BLOCK_CANDIDATE       = (1 << 7),
            DS_BLOCK_SURFACE         = (1 << 8),
            DS_BLOCK_TRANSFORM       = (1 << 9),
            DS_BLOCK_DMA             = (1 << 10),
            DS_BLOCK_FAILED          = (1 << 11),
            DS_BLOCK_CM              = (1 << 12),
            DS_BLOCK_NO_SCREEN_SHARE = (1 << 13),

            DS_CHECKS_COUNT = 14,
        };

        // keep in sync with socket1 output
        enum eSolitaryCheck : uint32_t {
            SC_OK = 0,

            SC_UNKNOWN      = (1 << 0),
            SC_NOTIFICATION = (1 << 1),
            SC_LOCK         = (1 << 2),
            SC_WORKSPACE    = (1 << 3),
            SC_WINDOWED     = (1 << 4),
            SC_DND          = (1 << 5),
            SC_SPECIAL      = (1 << 6),
            SC_ALPHA        = (1 << 7),
            SC_OFFSET       = (1 << 8),
            SC_CANDIDATE    = (1 << 9),
            SC_OPAQUE       = (1 << 10),
            SC_TRANSFORM    = (1 << 11),
            SC_OVERLAYS     = (1 << 12),
            SC_FLOAT        = (1 << 13),
            SC_WORKSPACES   = (1 << 14),
            SC_SURFACES     = (1 << 15),
            SC_ERRORBAR     = (1 << 16),
            SC_FADEOUT      = (1 << 17),

            SC_CHECKS_COUNT = 18,
        };

        // keep in sync with socket1 output
        enum eTearingCheck : uint8_t {
            TC_OK = 0,

            TC_UNKNOWN   = (1 << 0),
            TC_NOT_TORN  = (1 << 1),
            TC_USER      = (1 << 2),
            TC_ZOOM      = (1 << 3),
            TC_SUPPORT   = (1 << 4),
            TC_CANDIDATE = (1 << 5),
            TC_WINDOW    = (1 << 6),
            TC_HW_CURSOR = (1 << 7),

            TC_CHECKS_COUNT = 8,
        };

        // methods
        void                     onConnect(bool noRule);
        void                     onDisconnect(bool destroy = false);
        void                     markDirty(uint32_t flags);
        void                     clearDirty(uint32_t flags);
        void                     flushDirty(uint32_t mask = ~0u);
        uint32_t                 dirtyFlags() const {
            return m_dirtyFlags;
        }
        void                     applyCMType(NCMType::eCMType cmType, NTransferFunction::eTF cmSdrEotf);
        void                     addDamage(const pixman_region32_t* rg);
        void                     addDamage(const CRegion& rg);
        void                     addDamage(const CBox& box);
        void                     scheduleFrame(Aquamarine::IOutput::scheduleFrameReason reason = Aquamarine::IOutput::AQ_SCHEDULE_CLIENT_UNKNOWN);
        bool                     shouldSkipScheduleFrameOnMouseEvent();
        void                     setMirror(const std::string&);
        bool                     isMirror();
        float                    getDefaultScale();
        void                     changeWorkspace(const PHLWORKSPACE& pWorkspace, eWorkspaceChangeProps flag = WORKSPACE_CHANGE_UNKNOWN);
        void                     setSpecialWorkspace(const PHLWORKSPACE& pWorkspace, eWorkspaceChangeProps flag = WORKSPACE_CHANGE_UNKNOWN);
        PHLWORKSPACE             getCurrentWorkspace();
        void                     scheduleDone();
        uint32_t                 isSolitaryBlocked(bool full = false);
        void                     recheckSolitary();
        uint8_t                  isTearingBlocked(bool full = false);
        void                     updateSurfaceScaleTransformDetails();
        bool                     updateTearing();
        uint16_t                 isDSBlocked(bool full = false);
        bool                              attemptDirectScanout();
        std::optional<SScanoutPlaneBoxes> computeScanoutBoxesForSurface(const PHLWINDOW& candidate, const SP<CWLSurfaceResource>& surface) const;
        void                              handleDSleave();
        void                     setPipelinedScanoutSurface(const SP<CWLSurfaceResource>& surface);
        void                     updateScanoutFeedbackCandidate(const SP<CWLSurfaceResource>& surface);
        void                     noteScanoutFeedbackMiss();
        void                     resetScanoutFeedback();
        bool                     canAttemptDirectScanoutFast() const;
        void                     scheduleNoDamageFrameTimer(std::chrono::nanoseconds delay);
        void                     clearNoDamageFrameTimer();
        bool                     isMultiGPU();
        void                     setCTM(const Mat3x3& ctm);
        void                     onCursorMovedOnMonitor();
        void                     setDPMS(bool on);
        bool                     shouldUseSoftwareCursors();
        std::chrono::nanoseconds refreshInterval() const;
        Time::steady_tp          predictNextPresentTime(Time::steady_tp now) const;

        // IMonitorQueryable / IMonitorArrangeable
        virtual MONITORID                   id() const override;
        virtual std::string_view            name() const override;
        virtual std::string_view            description() const override;
        virtual std::string_view            shortDescription() const override;
        virtual bool                        matchesStaticSelector(std::string_view selector) const override;
        virtual Vector2D                    position() const override;
        virtual Vector2D                    size() const override;
        virtual Vector2D                    pixelSize() const override;
        virtual Vector2D                    transformedSize() const override;
        virtual float                       scale() const override;
        virtual Hyprutils::Math::eTransform transform() const override;
        virtual CBox                        logicalBox() const override;
        virtual CBox                        logicalBoxMinusReserved() const override;
        virtual Vector2D                    middle() const override;
        virtual void                        moveTo(const Vector2D& pos) override;
        virtual bool                        enabled() const override;
        virtual bool                        hasOutput() const override;
        virtual SP<Aquamarine::IOutput>     output() const override;
        virtual std::optional<Vector2D>     explicitPosition() const override;
        virtual Config::eAutoDirs           autoDirection() const override;
        virtual Vector2D                    xwaylandPosition() const override;
        virtual float                       xwaylandScale() const override;
        virtual void                        setXWaylandPosition(const Vector2D& pos) override;
        virtual void                        setXWaylandScale(float scale) override;

        //
        bool applyMonitorRule(Config::CMonitorRule&& pMonitorRule);
        bool applyMonitorRuleSoft(Config::CMonitorRule&& pMonitorRule);
        bool testMonitorRule(const Config::CMonitorRule& rule);

        //
        const Mat3x3&                                               getTransformMatrix();
        const Mat3x3&                                               getScaleMatrix();

        void                                                        debugLastPresentation(const std::string& message);

        bool                                                        supportsWideColor();
        bool                                                        supportsHDR();
        float                                                       minLuminance(float defaultValue = 0);
        int                                                         maxLuminance(int defaultValue = 80);
        int                                                         maxAvgLuminance(int defaultValue = 80);
        float                                                       maxFALL();
        float                                                       maxCLL();

        bool                                                        wantsWideColor();
        bool                                                        wantsHDR();

        bool                                                        inHDR();
        bool                                                        gammaRampsInUse();

        std::optional<NColorManagement::PImageDescription>          getFSImageDescription();
        std::optional<NColorManagement::PImageDescription>          getAutoHDRImageDescription(const SP<CWLSurfaceResource>& surface);
        NCMType::eCMType                                            getAutoHDRType();
        bool                                                        prefersHDRFor(PHLWINDOW window);

        NColorManagement::SPCPRimaries                              getMasteringPrimaries();
        NColorManagement::SImageDescription::SPCMasteringLuminances getMasteringLuminances();
        NColorManagement::PImageDescription                         getHDRImageDescription(NCMType::eCMType cmType);

        uint32_t                                                    getPreferredReadFormat();

        bool                                                        needsCM();
        /// Can do CM without shader (forDSmode ? check output image description : check workbuffer image description)
        bool                                canNoShaderCM(bool forDSmode = false);
        bool                                canDesktopNoShaderCTM();
        bool                                doesNoShaderCM();

        bool                                m_enabled             = false;
        bool                                m_renderingInitPassed = false;

        PHLWINDOWREF                        m_previousFSWindow;
        uint64_t                            m_previousFSDescId = 0;
        PHLWINDOWREF                        m_autoHDRWindow;
        bool                                m_needsHDRupdate         = false;
        bool                                m_hdrMetadataFromSurface = false;
        PHLWINDOWREF                        m_hdrMetadataWindow;

        std::optional<dev_t>                m_cachedAllocatorDRMDev;
        std::optional<dev_t>                m_cachedCompositorDRMDev;
        int                                 m_cachedAllocatorDRMFD  = -1;
        int                                 m_cachedCompositorDRMFD = -1;
        std::optional<bool>                 m_cachedSameGPU;

        NColorManagement::PImageDescription m_imageDescription   = NColorManagement::CImageDescription::from(NColorManagement::SImageDescription{});
        bool                                m_noShaderCTM        = false; // sets drm CTM, restore needed
        bool                                m_desktopNoShaderCTM = false; // desktop SDR primaries offloaded to KMS CTM

        bool                                m_blurFBDirty        = true;
        bool                                m_blurFBShouldRender = false;

        // For the list lookup

        bool operator==(const CMonitor& rhs) {
            return m_position == rhs.m_position && m_size == rhs.m_size && m_name == rhs.m_name;
        }

        bool                                needsACopyFB();
        bool                                needsUnmodifiedCopy();
        bool                                useFP16();
        NColorManagement::PImageDescription workBufferImageDescription();
        WP<Monitor::CMonitorResources>      resources();

      private:
        void                           updateMatrix();
        Mat3x3                         m_projMatrix;
        Mat3x3                         m_projOutputMatrix;

        void                           setSpecialWorkspaceVisualState(bool active);
        void                           commitDPMSState(bool state);
        void                           clearDpmsRetry();
        void                           scheduleModeRetry();
        void                           clearModeRetry();
        void                           updateVCGTRamps();
        void                           onImageDescriptionChanged();
        bool                           trySetFormat(std::span<const uint32_t> formats);

        bool                           m_doneScheduled  = false;
        bool                           m_vcgtRampsSet   = false;
        int                            m_modeRetryCount = 0;
        SP<EventLoop::CEventLoopTimer> m_modeRetryTimer;

        // Resources
        UP<Monitor::CMonitorResources> m_resources;
        // cached should contain one of predefined descriptions for FP16: sRGB primaries with either linear TF by default and in HDR mode or monitor's TF in SDR with render:fp16_sdr_tf = 0
        // avoids lookup for an id when ::from is used
        NColorManagement::PImageDescription m_cachedInternalDescription = NColorManagement::CImageDescription::from(NColorManagement::SImageDescription{});

        struct {
            CHyprSignalListener frame;
            CHyprSignalListener destroy;
            CHyprSignalListener state;
            CHyprSignalListener needsFrame;
            CHyprSignalListener presented;
            CHyprSignalListener commit;
            CHyprSignalListener commitResult;
        } m_listeners;

        int   m_supportsWideColor = 0;
        int   m_supportsHDR       = 0;
        float m_minLuminance      = -1.0f;
        int   m_maxLuminance      = -1;
        int   m_maxAvgLuminance   = -1;
    };
}
