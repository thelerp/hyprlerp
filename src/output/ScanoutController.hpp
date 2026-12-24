#pragma once

#include "../desktop/DesktopTypes.hpp"
#include "../helpers/math/CornerRadii.hpp"
#include "../helpers/math/Math.hpp"
#include "../helpers/memory/Memory.hpp"

#include <aquamarine/output/Output.hpp>
#include <hyprutils/os/FileDescriptor.hpp>
#include <cstdint>
#include <optional>
#include <span>

class CWLSurfaceResource;
class IHLBuffer;

namespace Monitor {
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

    struct SOverlayTestKey {
        WP<CWLSurfaceResource>        surface;
        uint32_t                      format     = 0;
        uint64_t                      modifier   = 0;
        Vector2D                      size;
        CBox                          srcBox;
        CBox                          dstBox;
        Aquamarine::eOutputColorRange colorRange = Aquamarine::AQ_OUTPUT_COLOR_RANGE_AUTO;

        bool                          matches(const SP<CWLSurfaceResource>& surf, uint32_t fmt, uint64_t mod, const Vector2D& sz, const CBox& src, const CBox& dst,
                                              Aquamarine::eOutputColorRange range) const {
            return surface.lock() == surf && format == fmt && modifier == mod && size == sz && srcBox == src && dstBox == dst && colorRange == range;
        }
    };

    bool boxIntersectsRoundedCorners(const CBox& innerBox, const CBox& outerBox, const Math::SCornerRadii& radii);
    bool isOverlayCandidateEligible(const SOverlayEligibilityInput& in);
    bool selectOverlayCandidate(CMonitor& monitor);
#endif

    class CScanoutController {
      public:
        static constexpr uint32_t SCANOUT_FEEDBACK_DEBOUNCE_FRAMES = 15;

        explicit CScanoutController(CMonitor& monitor);
        ~CScanoutController() = default;

        CScanoutController(const CScanoutController&)            = delete;
        CScanoutController(CScanoutController&&)                 = delete;
        CScanoutController& operator=(const CScanoutController&) = delete;
        CScanoutController& operator=(CScanoutController&&)      = delete;

        uint16_t                          isDSBlocked(bool full = false);
        bool                              attemptDirectScanout();
        std::optional<SScanoutPlaneBoxes> computeScanoutBoxesForSurface(const PHLWINDOW& candidate, const SP<CWLSurfaceResource>& surface) const;
        void                              handleDSleave();
        void                              setPipelinedScanoutSurface(const SP<CWLSurfaceResource>& surface);
        void                              updateScanoutFeedbackCandidate(const SP<CWLSurfaceResource>& surface);
        void                              noteScanoutFeedbackMiss();
        void                              resetScanoutFeedback();
        bool                              canAttemptDirectScanoutFast() const;
        void                              resetFailedScanout();
        void                              resetOnDisconnect();
        void                              resetOnDestroy();

#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
        bool          selectOverlayCandidate();
        bool          isActiveOverlaySurface(const SP<CWLSurfaceResource>& surface) const;
        bool          hasActiveOverlay() const;
        void          clearActiveOverlay(bool damagePrimary = true);
        WP<IHLBuffer> takePendingOverlayBuffer();
        void          setPendingOverlayBuffer(const WP<IHLBuffer>& buffer);
#endif

      private:
        CMonitor&                        m_monitor;
        WP<CWLSurfaceResource>           m_scanoutCandidateSurface;
        WP<CWLSurfaceResource>           m_scanoutFeedbackSurface;
        WP<CWLSurfaceResource>           m_pipelinedScanoutSurface;
        uint32_t                         m_scanoutCandidateFrames = 0;
        uint32_t                         m_scanoutMissFrames      = 0;
        std::optional<SFailedScanoutKey> m_failedScanout;

#ifdef AQUAMARINE_HAS_OVERLAY_PLANES
        WP<CWLSurfaceResource>         m_activeOverlaySurface;
        WP<IHLBuffer>                  m_pendingOverlayBuffer;
        std::optional<CBox>            m_activeOverlayBox;
        std::optional<SOverlayTestKey> m_activeOverlayKey;
        std::optional<SOverlayTestKey> m_failedOverlay;
        Hyprutils::OS::CFileDescriptor m_overlayInFence;
#endif
    };
}
