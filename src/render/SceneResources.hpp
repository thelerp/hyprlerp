#pragma once

#include "../desktop/DesktopTypes.hpp"
#include "../helpers/Format.hpp"
#include "../helpers/cm/ColorManagement.hpp"
#include "../helpers/math/CornerRadii.hpp"
#include "../helpers/signal/Signal.hpp"
#include <cstddef>
#include <cstdint>
#include <drm_fourcc.h>
#include <hyprutils/math/Box.hpp>
#include <hyprutils/math/Vector2D.hpp>
#include <optional>
#include <vector>

class CWLSurfaceResource;

namespace Render {
    class IFramebuffer;
    class ITexture;

    struct SSceneBufferDescription {
        DRMFormat                           format = DRM_FORMAT_INVALID;
        NColorManagement::PImageDescription imageDescription;
    };

    struct SSubtreeSurfaceFingerprint {
        uint32_t texID          = 0;
        uint64_t generation     = 0;
        uint8_t  texType        = 0;
        bool     texOpaque      = false;
        Vector2D bufferSize     = {};
        Vector2D surfaceSize    = {};
        Vector2D localOffset    = {};
        uint32_t transform      = 0;
        int      bufferScale    = 1;
        bool     hasSource      = false;
        CBox     viewportSource = {};
        bool     hasDest        = false;
        Vector2D viewportDest   = {};
        uint64_t imageDescId    = 0;
        float    alphaModifier  = 1.F;
        float    overallOpacity = 1.F;
    };

    struct SSubtreeDecorationFingerprint {
        int8_t   type      = -1;
        uint64_t stateHash = 0;
    };

    struct SSubtreeContentInput {
        std::vector<SSubtreeSurfaceFingerprint>    surfaces;
        std::vector<SSubtreeDecorationFingerprint> decorations;
        Vector2D                                   windowSize            = {};
        Vector2D                                   reportedSize          = {};
        Vector2D                                   canvasLocalOrigin     = {};
        Vector2D                                   currentBoxLocalOrigin = {};
        bool                                       hasClientCrop         = false;
        CBox                                       clientCrop            = {};
        CBox                                       effectiveClientGeom   = {};
        float                                      alpha                 = 1.F;
        float                                      fadeAlpha             = 1.F;
        float                                      dimPercent            = 0.F;
        float                                      notRespondingTint     = 0.F;
        Math::SCornerRadii                         rounding;
        Math::SCornerRadii                         surfaceRounding;
        float                                      roundingPower      = 2.F;
        bool                                       active             = false;
        bool                                       decorated          = false;
        bool                                       fullscreen         = false;
        bool                                       opaqueRule         = false;
        bool                                       rgbxRule           = false;
        bool                                       nearestNeighbor    = false;
        bool                                       animatingIn        = false;
        bool                                       stretchForSizeAnim = false;
        bool                                       sizeAnimating      = false;
        bool                                       hasBlur            = false;
        bool                                       needsMatte         = false;
        CBox                                       matteLocalBox      = {};
        Math::SCornerRadii                         matteRound;
        float                                      matteRoundingPower = 2.F;
        uint64_t                                   targetImageDescId  = 0;
    };

    SSubtreeSurfaceFingerprint fingerprintSubtreeSurface(const SP<CWLSurfaceResource>& surface, const Vector2D& localOffset = {});
    uint64_t                   computeSubtreeContentHash(const SSubtreeContentInput& input);

    struct SSubtreeCacheKey {
        uint64_t contentHash     = 0;
        Vector2D targetPixelSize = {};
        uint32_t drmFormat       = DRM_FORMAT_INVALID;
        float    monitorScale    = 1.F;

        bool     operator==(const SSubtreeCacheKey& other) const = default;
    };

    struct SSubtreeCacheKeyHash {
        size_t operator()(const SSubtreeCacheKey& key) const noexcept;
    };

    struct SSubtreeCacheEntry {
        SSubtreeCacheKey key;
        SP<IFramebuffer> fb;
        SP<IFramebuffer> matteFB;
        uint64_t         lastUsedFrame  = 0;
        size_t           estimatedBytes = 0;
    };

    class CSubtreeCache {
      public:
        static constexpr size_t   MAX_ENTRIES           = 16;
        static constexpr size_t   MAX_BYTES             = 64ULL * 1024ULL * 1024ULL;
        static constexpr uint64_t DEFAULT_MAX_IDLE_FRAMES = 2;

        CSubtreeCache() = default;
        ~CSubtreeCache();

        CSubtreeCache(const CSubtreeCache&)            = delete;
        CSubtreeCache& operator=(const CSubtreeCache&) = delete;

        static size_t  estimateEntryBytes(const Vector2D& targetPixelSize, uint32_t drmFormat, bool hasMatte);

        SSubtreeCacheEntry* find(const void* ownerKey, const SSubtreeCacheKey& key, uint64_t frameIndex);
        bool                takeReusable(const void* ownerKey, const Vector2D& targetPixelSize, uint32_t drmFormat, bool needMatte, SP<IFramebuffer>& outFB,
                                         SP<IFramebuffer>& outMatteFB);
        bool                store(const void* ownerKey, const SSubtreeCacheKey& key, SP<IFramebuffer> fb, SP<IFramebuffer> matteFB, uint64_t frameIndex);
        void                invalidate(const void* ownerKey);
        void                pruneUnused(uint64_t currentFrame, uint64_t maxIdleFrames = DEFAULT_MAX_IDLE_FRAMES);
        void                clear();

        size_t              entryCount() const;
        size_t              totalBytes() const;

      private:
        struct SSlot {
            const void*        owner = nullptr;
            SSubtreeCacheEntry entry;
            uint64_t           accessOrder = 0;
        };

        static SSubtreeCacheKey normalizeKey(const SSubtreeCacheKey& key);
        void                    releaseEntry(SSubtreeCacheEntry& entry, bool& eglCurrent);
        void                    evictToFit(size_t incomingBytes, bool& eglCurrent);

        std::vector<SSlot>      m_slots;
        size_t                  m_totalBytes  = 0;
        uint64_t                m_accessClock = 0;
    };

    // The monitor adapter uses its existing authoritative flags. Isolated owners
    // retain allocations between sessions, but never reuse previous scene pixels.
    class CSceneResources {
      public:
        explicit CSceneResources(PHLMONITORREF monitor);
        explicit CSceneResources(SP<IFramebuffer> blurFramebuffer, std::optional<SSceneBufferDescription> bufferDescription = std::nullopt);
        ~CSceneResources();

        CSceneResources(const CSceneResources&)                                         = delete;
        CSceneResources&                              operator=(const CSceneResources&) = delete;

        bool                                          isolated() const;
        const std::optional<SSceneBufferDescription>& bufferDescription() const;
        bool                                          prepare(const Vector2D& size, DRMFormat format, NColorManagement::PImageDescription description);
        SP<IFramebuffer>                              blurFramebuffer() const;
        SP<ITexture>                                  blurTexture() const;
        bool                                          canPrecomputeBlur() const;
        SP<IFramebuffer>                              prepareWorkBuffer(SP<IFramebuffer> framebuffer) const;
        bool                                          blurDirty() const;
        void                                          setBlurDirty(bool dirty);
        bool                                          blurQueued() const;
        void                                          setBlurQueued(bool queued);
        void                                          completePreBlur();

        CSubtreeCache&                                subtreeCache();
        const CSubtreeCache&                          subtreeCache() const;
        uint64_t                                      subtreeFrameIndex() const;
        void                                          advanceSubtreeFrame(uint64_t maxIdleFrames = CSubtreeCache::DEFAULT_MAX_IDLE_FRAMES);

      private:
        PHLMONITORREF                                m_monitor;
        SP<IFramebuffer>                             m_blurFramebuffer;
        const std::optional<SSceneBufferDescription> m_bufferDescription;
        bool                                         m_isolated = false;
        bool                                         m_dirty    = true;
        bool                                         m_queued   = false;
        bool                                         m_valid    = false;
        bool                                         m_prepared = false;

        CSubtreeCache                                m_subtreeCache;
        uint64_t                                     m_subtreeFrameIndex = 0;

        struct {
            CHyprSignalListener renderStage;
            CHyprSignalListener windowClose;
            CHyprSignalListener windowDestroy;
            CHyprSignalListener dpmsChanged;
        } m_listeners;
    };
}
