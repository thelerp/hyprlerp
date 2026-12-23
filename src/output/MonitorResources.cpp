#include "MonitorResources.hpp"
#include "../screenshare/ScreenshareManager.hpp"
#include "../helpers/cm/ColorManagement.hpp"
#include "../render/Renderer.hpp"
#include "../render/SceneResources.hpp"
#include "../render/OpenGL.hpp"
#include "../config/ConfigValue.hpp"
#include <algorithm>
#include <cstdint>
#include <format>
#include <limits>

using namespace Monitor;
using namespace NColorManagement;

static Vector2D blurFBSize(const Vector2D& size) {
    return {sc<double>(std::max(1, sc<int>(size.x) / 2)), sc<double>(std::max(1, sc<int>(size.y) / 2))};
}

static void prepareWorkBufferRelease() {
    // Timer expiry also runs when no frame has made the rendering context current.
    if (Render::GL::gl())
        Render::GL::gl()->makeEGLCurrent();
}

CMonitorResources::CMonitorResources(WP<CMonitor> monitor, DRMFormat format, Vector2D size, NColorManagement::PImageDescription imageDescription) :
    m_stencilTex(Render::renderer()->createStencilTexture(size.x, size.y)), m_blurFB(Render::renderer()->createFB(std::format("Monitor {} blur FB", monitor->m_name))),
    m_monitor(monitor), m_drmFormat(format), m_size(size), m_imageDescription(imageDescription),
    m_workBuffers(
        [this] {
            auto buffer = Render::renderer()->createFB(std::format("Monitor {} workbuffer", m_monitor->m_name));
            if (buffer)
                buffer->addStencil(m_stencilTex);
            return buffer;
        },
        prepareWorkBufferRelease, std::numeric_limits<uint64_t>::max()),
    m_sizedWorkBuffers([this] { return Render::renderer()->createFB(std::format("Monitor {} sized workbuffer", m_monitor->m_name)); }, prepareWorkBufferRelease) {
    m_blurFB->setImageDescription(m_imageDescription);
    monitor->m_blurFBDirty = true;
    m_sceneResources       = makeShared<Render::CSceneResources>(monitor);
}

CMonitorResources::~CMonitorResources() {
    prepareWorkBufferRelease();
    m_blurScratch.releaseAll();
}

bool SBlurScratchPyramid::acquire(const Vector2D& size, DRMFormat fmt, int shift, int maxLevel, bool needHalfUp,
                                  const std::function<SP<Render::IFramebuffer>(const std::string&)>& createFB,
                                  const std::function<void(const SP<Render::IFramebuffer>&)>&        onAlloc) {
    if (monitorSize != size || format != fmt || baseShift != shift) {
        releaseAll();
        monitorSize = size;
        format      = fmt;
        baseShift   = shift;
    }

    const int monW    = std::max(1, sc<int>(size.x));
    const int monH    = std::max(1, sc<int>(size.y));
    const int clamped = std::clamp(maxLevel, 0, sc<int>(MAX_LEVELS) - 1);

    auto      makeFB = [&](const std::string& name) -> SP<Render::IFramebuffer> {
        if (createFB)
            return createFB(name);
        return Render::renderer() ? Render::renderer()->createFB(name) : nullptr;
    };

    auto ensureFB = [&](SP<Render::IFramebuffer>& fb, const std::string& name, int w, int h, bool& reallocated) -> bool {
        if (!fb) {
            fb = makeFB(name);
            if (!fb)
                return false;
        }
        if (!fb->isAllocated() || sc<int>(fb->m_size.x) != w || sc<int>(fb->m_size.y) != h || fb->m_drmFormat != fmt) {
            if (!fb->alloc(w, h, fmt))
                return false;
            reallocated = true;
            if (onAlloc)
                onAlloc(fb);
        }
        return true;
    };

    for (int i = 1; i <= clamped; ++i) {
        const int lvlShift    = i + shift;
        const int lvlW        = std::max(1, (monW + (1 << lvlShift) - 1) >> lvlShift);
        const int lvlH        = std::max(1, (monH + (1 << lvlShift) - 1) >> lvlShift);
        bool      reallocated = false;
        if (!ensureFB(levels[sc<size_t>(i)], "kawase-mip-" + std::to_string(i), lvlW, lvlH, reallocated))
            return false;
        if (i == 1 && reallocated) {
            levels1OwnerId = 0;
            ++levels1Gen;
        }
        levelLastUsedFrame[sc<size_t>(i)] = frameCounter;
    }

    if (needHalfUp) {
        const int baseDiv     = 1 << (1 + shift);
        const int halfW       = std::max(1, (monW + baseDiv - 1) >> (1 + shift));
        const int halfH       = std::max(1, (monH + baseDiv - 1) >> (1 + shift));
        bool      reallocated = false;
        if (!ensureFB(halfUp, "kawase-half-up", halfW, halfH, reallocated))
            return false;
        if (reallocated) {
            halfUpOwnerId = 0;
            ++halfUpGen;
        }
        halfUpLastUsedFrame = frameCounter;
    }

    peakLevel     = std::max(peakLevel, clamped);
    usedThisFrame = true;
    idleFrames    = 0;
    lastUsed      = std::chrono::steady_clock::now();
    return true;
}

void SBlurScratchPyramid::markLevels1Write(uint64_t ownerId, bool preserveOwnerCache) {
    if (!preserveOwnerCache || levels1OwnerId != ownerId) {
        levels1OwnerId = preserveOwnerCache ? ownerId : 0;
        ++levels1Gen;
    }
}

void SBlurScratchPyramid::markHalfUpWrite(uint64_t ownerId, bool preserveOwnerCache) {
    if (!preserveOwnerCache || halfUpOwnerId != ownerId) {
        halfUpOwnerId = preserveOwnerCache ? ownerId : 0;
        ++halfUpGen;
    }
}

void SBlurScratchPyramid::touchCachedLevels1() {
    usedThisFrame         = true;
    idleFrames            = 0;
    levelLastUsedFrame[1] = frameCounter;
    lastUsed              = std::chrono::steady_clock::now();
}

void SBlurScratchPyramid::touchCachedHalfUp() {
    usedThisFrame       = true;
    idleFrames          = 0;
    halfUpLastUsedFrame = frameCounter;
    lastUsed            = std::chrono::steady_clock::now();
}

void SBlurScratchPyramid::tickFrame() {
    ++frameCounter;

    if (!hasAllocatedBuffers()) {
        usedThisFrame = false;
        idleFrames    = 0;
        peakLevel     = 0;
        return;
    }

    if (usedThisFrame) {
        usedThisFrame = false;
        idleFrames    = 0;
    } else {
        ++idleFrames;
        if (idleFrames >= FULL_SCRATCH_IDLE_FRAMES) {
            releaseAll();
            return;
        }
    }

    int highestAllocated = 0;
    for (size_t i = 1; i < levels.size(); ++i) {
        if (!levels[i])
            continue;
        if (!levels[i]->isAllocated()) {
            levels[i].reset();
            continue;
        }

        const uint32_t threshold = (i == 1 && levels1OwnerId != 0) ? FULL_SCRATCH_IDLE_FRAMES : UNUSED_LEVEL_IDLE_FRAMES;
        if ((frameCounter - levelLastUsedFrame[i]) >= threshold) {
            levels[i]->release();
            levels[i].reset();
            if (i == 1) {
                levels1OwnerId = 0;
                ++levels1Gen;
            }
        } else {
            highestAllocated = sc<int>(i);
        }
    }

    if (halfUp) {
        if (!halfUp->isAllocated()) {
            halfUp.reset();
        } else {
            const uint32_t threshold = (halfUpOwnerId != 0) ? FULL_SCRATCH_IDLE_FRAMES : UNUSED_LEVEL_IDLE_FRAMES;
            if ((frameCounter - halfUpLastUsedFrame) >= threshold) {
                halfUp->release();
                halfUp.reset();
                halfUpOwnerId = 0;
                ++halfUpGen;
            }
        }
    }

    peakLevel = highestAllocated;
}

bool SBlurScratchPyramid::trimIdle(std::chrono::steady_clock::time_point now, std::chrono::seconds maxIdle, bool aggressive) {
    if (!hasAllocatedBuffers())
        return false;

    if (aggressive || (now - lastUsed) >= maxIdle) {
        releaseAll();
        return false;
    }

    return true;
}

void SBlurScratchPyramid::releaseAll() {
    for (auto& lvl : levels) {
        if (lvl) {
            lvl->release();
            lvl.reset();
        }
    }
    if (halfUp) {
        halfUp->release();
        halfUp.reset();
    }
    levels1OwnerId = 0;
    ++levels1Gen;
    halfUpOwnerId = 0;
    ++halfUpGen;
    idleFrames    = 0;
    peakLevel     = 0;
    usedThisFrame = false;
}

bool SBlurScratchPyramid::hasAllocatedBuffers() const {
    for (size_t i = 1; i < levels.size(); ++i) {
        if (levels[i] && levels[i]->isAllocated())
            return true;
    }
    return halfUp && halfUp->isAllocated();
}

SBlurScratchPyramid& CMonitorResources::blurScratch() {
    return m_blurScratch;
}

const SBlurScratchPyramid& CMonitorResources::blurScratch() const {
    return m_blurScratch;
}

void CMonitorResources::tickBlurScratchFrame() {
    m_blurScratch.tickFrame();
}

const SP<Render::CSceneResources>& CMonitorResources::sceneResources() const {
    return m_sceneResources;
}

bool CMonitorResources::prepareSceneResources(Render::CSceneResources& resources) const {
    return resources.prepare(m_size, m_drmFormat, m_imageDescription);
}

void CMonitorResources::initFB(SP<Render::IFramebuffer> fb) {
    fb->addStencil(m_stencilTex);
    fb->alloc(m_size.x, m_size.y, m_drmFormat);
    fb->setImageDescription(m_imageDescription);
}

void CMonitorResources::setImageDescription(NColorManagement::PImageDescription imageDescription) {
    if (m_imageDescription == imageDescription)
        return;
    m_imageDescription = imageDescription;
    m_blurFB->setImageDescription(imageDescription);
    m_workBuffers.setImageDescription(imageDescription);
    m_sizedWorkBuffers.setImageDescription(imageDescription);
    if (m_monitorMirrorFB)
        m_monitorMirrorFB->setImageDescription(getMirrorTexImageDescription());
    if (m_mirrorTex)
        m_mirrorTex->m_imageDescription = getMirrorTexImageDescription();
    invalidateMirrorFB();
}

SP<Render::IFramebuffer> CMonitorResources::getUnusedWorkBuffer() {
    return m_workBuffers.acquire(m_size, m_drmFormat, m_imageDescription);
}

SP<Render::IFramebuffer> CMonitorResources::getUnusedWorkBuffer(const Vector2D& size) {
    return m_sizedWorkBuffers.acquire(size, m_drmFormat, m_imageDescription);
}

SP<Render::IFramebuffer> CMonitorResources::getUnusedWorkBuffer(DRMFormat format, NColorManagement::PImageDescription imageDescription, std::optional<Vector2D> size) {
    if (!imageDescription)
        return nullptr;

    return size ? m_sizedWorkBuffers.acquire(*size, format, imageDescription, true) : m_workBuffers.acquire(m_size, format, imageDescription, true);
}

void CMonitorResources::forEachUnusedFB(std::function<void(SP<Render::IFramebuffer>)> callback, bool includeNamed) {
    m_workBuffers.forEachUnused(callback);
    m_sizedWorkBuffers.forEachUnused(callback);
    if (includeNamed) {
        if (m_blurFB && m_blurFB->isAllocated() && m_blurFB.strongRef() < 2)
            callback(m_blurFB);
        if (hasMirrorFB() && m_monitorMirrorFB.strongRef() < 2)
            callback(m_monitorMirrorFB);
    }
}

bool CMonitorResources::hasMirrorFB() const {
    return m_monitorMirrorFB && m_monitorMirrorFB->isAllocated();
}

bool CMonitorResources::shouldKeepMirrorFB() const {
    return !m_monitor->m_mirrors.empty() || Screenshare::mgr()->isOutputBeingSSd(m_monitor.lock());
}

void CMonitorResources::releaseMirrorFB() {
    if (m_monitorMirrorFB)
        m_monitorMirrorFB->release();

    invalidateMirrorFB();
}

void CMonitorResources::invalidateMirrorFB() {
    m_mirrorFBValid            = false;
    m_mirrorFBNeedsFullRefresh = true;
    m_mirrorFBStaleDamage.clear();
}

void CMonitorResources::markMirrorFBStale(const CRegion& damage) {
    if (damage.empty() || !hasMirrorFB() || !m_mirrorFBValid)
        return;

    m_mirrorFBStaleDamage.add(damage).intersect(CBox{{}, mirrorFBDamageSize()});
}

void CMonitorResources::markMirrorFBStale() {
    if (!hasMirrorFB() || !m_mirrorFBValid)
        return;

    m_mirrorFBNeedsFullRefresh = true;
    m_mirrorFBStaleDamage.clear();
}

void CMonitorResources::markMirrorFBUpdated() {
    m_mirrorFBValid            = true;
    m_mirrorFBNeedsFullRefresh = false;
    m_mirrorFBStaleDamage.clear();
}

CRegion CMonitorResources::pendingMirrorFBDamage() const {
    const auto DAMAGE_SIZE = mirrorFBDamageSize();
    if (!hasMirrorFB() || !m_mirrorFBValid || m_mirrorFBNeedsFullRefresh)
        return CRegion{0, 0, DAMAGE_SIZE.x, DAMAGE_SIZE.y};

    return m_mirrorFBStaleDamage.copy();
}

SP<Render::IFramebuffer> CMonitorResources::mirrorFB() {
    if (!m_monitorMirrorFB)
        m_monitorMirrorFB = Render::renderer()->createFB(std::format("Monitor {} mirror FB", m_monitor->m_name));

    if (!m_monitorMirrorFB->isAllocated()) {
        m_monitorMirrorFB->alloc(m_size.x, m_size.y, m_monitor->m_activeMonitorRule.m_enable10bit ? DRM_FORMAT_XRGB2101010 : DRM_FORMAT_XRGB8888);
        m_monitorMirrorFB->setImageDescription(getMirrorTexImageDescription());
    }

    return m_monitorMirrorFB;
}

SP<Render::ITexture> CMonitorResources::getMirrorTexture() {
    return hasMirrorFB() ? mirrorFB()->getTexture() : nullptr;
}

NColorManagement::PImageDescription CMonitorResources::getMirrorTexImageDescription() {
    const auto TF = m_imageDescription->value().transferFunction;
    if (TF == CM_TRANSFER_FUNCTION_GAMMA22 || TF == CM_TRANSFER_FUNCTION_SRGB)
        return m_imageDescription;

    return DEFAULT_SRGB_IMAGE_DESCRIPTION;
}

Vector2D CMonitorResources::mirrorFBDamageSize() const {
    return m_monitor->m_transformedSize;
}

void CMonitorResources::enableMirror() {
    if (m_mirrorTex)
        return;
    m_mirrorTex = Render::renderer()->createTexture();
    m_mirrorTex->allocate({m_size.x, m_size.y}, m_monitor->m_activeMonitorRule.m_enable10bit ? DRM_FORMAT_XRGB2101010 : DRM_FORMAT_XRGB8888);
    m_mirrorTex->m_imageDescription = getMirrorTexImageDescription();
    m_monitor->m_blurFBDirty        = true;
}

void CMonitorResources::disableMirror() {
    if (m_mirrorTex)
        m_monitor->m_blurFBDirty = true;
    m_mirrorTex.reset();
}

SP<Render::IFramebuffer> CMonitorResources::ensureBlurFB() {
    if (!m_blurFB)
        return nullptr;

    const auto blurSize = blurFBSize(m_size);
    if (!m_blurFB->isAllocated() || m_blurFB->m_size != blurSize || m_blurFB->m_drmFormat != m_drmFormat) {
        if (!m_blurFB->alloc(sc<int>(blurSize.x), sc<int>(blurSize.y), m_drmFormat))
            return nullptr;
        m_blurFB->setImageDescription(m_imageDescription);
    }

    return m_blurFB;
}

void CMonitorResources::refreshBlurFB() {
    static auto PBLURENABLED = CConfigValue<Config::BOOL>("decoration:blur:enabled");

    if (!*PBLURENABLED) {
        if (m_blurFB && m_blurFB->isAllocated())
            m_blurFB->release();
    } else if (m_blurFB && m_blurFB->isAllocated()) {
        const auto blurSize = blurFBSize(m_size);
        if (m_blurFB->m_size != blurSize || m_blurFB->m_drmFormat != m_drmFormat) {
            m_blurFB->alloc(sc<int>(blurSize.x), sc<int>(blurSize.y), m_drmFormat);
            m_blurFB->setImageDescription(m_imageDescription);
        }
    }
}

void CMonitorResources::trimForDPMSOff() {
    prepareWorkBufferRelease();

    m_workBuffers.trimUnused();
    m_sizedWorkBuffers.trimUnused();
    m_blurScratch.releaseAll();

    if (m_blurFB && m_blurFB->isAllocated()) {
        m_blurFB->release();
        if (m_monitor)
            m_monitor->m_blurFBDirty = true;
    }

    if (m_stencilTex && m_stencilTex->ok())
        m_stencilTex = Render::renderer()->createStencilTexture(sc<int>(m_size.x), sc<int>(m_size.y));

    if (hasMirrorFB() && !shouldKeepMirrorFB())
        releaseMirrorFB();
}
