#pragma once

#include "Monitor.hpp"
#include "WorkBufferPool.hpp"
#include "../helpers/Format.hpp"
#include "../render/Framebuffer.hpp"
#include <hyprutils/math/Vector2D.hpp>
#include <array>
#include <chrono>
#include <functional>

namespace Render {
    class CSceneResources;
}

namespace Monitor {
    struct SBlurScratchPyramid {
        static constexpr size_t                          MAX_LEVELS               = 9; // indices 1..8
        static constexpr uint32_t                        UNUSED_LEVEL_IDLE_FRAMES = 60;
        static constexpr uint32_t                        FULL_SCRATCH_IDLE_FRAMES = 300;

        Vector2D                                         monitorSize;
        DRMFormat                                        format    = DRM_FORMAT_INVALID;
        int                                              baseShift = 0;
        std::array<SP<Render::IFramebuffer>, MAX_LEVELS> levels;
        SP<Render::IFramebuffer>                         halfUp;

        uint64_t                                         levels1OwnerId = 0;
        uint64_t                                         levels1Gen     = 0;
        uint64_t                                         halfUpOwnerId  = 0;
        uint64_t                                         halfUpGen      = 0;

        uint32_t                                         frameCounter        = 0;
        uint32_t                                         idleFrames          = 0;
        int                                              peakLevel           = 0;
        bool                                             usedThisFrame       = false;
        std::array<uint32_t, MAX_LEVELS>                 levelLastUsedFrame  = {};
        uint32_t                                         halfUpLastUsedFrame = 0;
        std::chrono::steady_clock::time_point            lastUsed            = {};

        bool                                             acquire(const Vector2D& size, DRMFormat fmt, int shift, int maxLevel, bool needHalfUp,
                                                                 const std::function<SP<Render::IFramebuffer>(const std::string&)>& createFB = nullptr,
                                                                 const std::function<void(const SP<Render::IFramebuffer>&)>&        onAlloc  = nullptr);
        void                                             markLevels1Write(uint64_t ownerId, bool preserveOwnerCache);
        void                                             markHalfUpWrite(uint64_t ownerId, bool preserveOwnerCache);
        void                                             touchCachedLevels1();
        void                                             touchCachedHalfUp();
        void                                             tickFrame();
        bool                                             trimIdle(std::chrono::steady_clock::time_point now, std::chrono::seconds maxIdle, bool aggressive);
        void                                             releaseAll();
        bool                                             hasAllocatedBuffers() const;
    };

    class CMonitorResources {
      public:
        CMonitorResources(WP<CMonitor> monitor, DRMFormat format, Vector2D size, NColorManagement::PImageDescription imageDescription);
        ~CMonitorResources();

        SP<Render::IFramebuffer>           getUnusedWorkBuffer();
        SP<Render::IFramebuffer>           getUnusedWorkBuffer(const Vector2D& size);
        SP<Render::IFramebuffer>           getUnusedWorkBuffer(DRMFormat format, NColorManagement::PImageDescription imageDescription, std::optional<Vector2D> size = std::nullopt);
        void                               forEachUnusedFB(std::function<void(SP<Render::IFramebuffer>)> callback, bool includeNamed = false);
        bool                               hasMirrorFB() const;
        bool                               shouldKeepMirrorFB() const;
        void                               releaseMirrorFB();
        void                               invalidateMirrorFB();
        void                               markMirrorFBStale(const CRegion& damage);
        void                               markMirrorFBStale();
        void                               markMirrorFBUpdated();
        CRegion                            pendingMirrorFBDamage() const;
        void                               enableMirror();
        void                               disableMirror();
        SP<Render::IFramebuffer>           mirrorFB();
        SP<Render::ITexture>               getMirrorTexture();
        SP<Render::IFramebuffer>           ensureBlurFB();
        void                               refreshBlurFB();
        void                               trimForDPMSOff();
        SBlurScratchPyramid&               blurScratch();
        const SBlurScratchPyramid&         blurScratch() const;
        void                               tickBlurScratchFrame();
        const SP<Render::CSceneResources>& sceneResources() const;
        bool                               prepareSceneResources(Render::CSceneResources& resources) const;
        SP<Render::ITexture>               m_mirrorTex;

        SP<Render::ITexture>               m_stencilTex; // TODO fix blur ignore alpha and remove
        SP<Render::IFramebuffer>           m_blurFB;

      private:
        void                                initFB(SP<Render::IFramebuffer> fb);
        void                                setImageDescription(NColorManagement::PImageDescription imageDescription);
        NColorManagement::PImageDescription getMirrorTexImageDescription();
        Vector2D                            mirrorFBDamageSize() const;

        SP<Render::IFramebuffer>            m_monitorMirrorFB;
        CRegion                             m_mirrorFBStaleDamage;
        WP<CMonitor>                        m_monitor;
        DRMFormat                           m_drmFormat;
        Vector2D                            m_size;
        NColorManagement::PImageDescription m_imageDescription;
        bool                                m_mirrorFBValid            = false;
        bool                                m_mirrorFBNeedsFullRefresh = true;

        CWorkBufferPool                     m_workBuffers;
        CWorkBufferPool                     m_sizedWorkBuffers;
        SBlurScratchPyramid                 m_blurScratch;
        SP<Render::CSceneResources>         m_sceneResources;

        friend class CMonitor;
    };
}
