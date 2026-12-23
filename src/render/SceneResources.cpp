#include "SceneResources.hpp"
#include "BackdropHash.hpp"
#include "Framebuffer.hpp"
#include "OpenGL.hpp"
#include "Texture.hpp"
#include "../desktop/view/WLSurface.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../event/EventBus.hpp"
#include "../output/Monitor.hpp"
#include "../output/MonitorResources.hpp"
#include "../protocols/core/Compositor.hpp"
#include <hyprgraphics/egl/Egl.hpp>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

using namespace Render;

namespace {
    namespace BH = Render::BackdropHash;

    void mixVec2(uint64_t& h, const Vector2D& v) {
        BH::mixDouble(h, v.x == 0.0 ? 0.0 : v.x);
        BH::mixDouble(h, v.y == 0.0 ? 0.0 : v.y);
    }

    void mixNormalizedFloat(uint64_t& h, float f) {
        BH::mixFloat(h, f == 0.F ? 0.F : f);
    }

    size_t bytesPerPixelForFormat(uint32_t drmFormat) {
        if (const auto fmt = Hyprgraphics::Egl::getPixelFormatFromDRM(drmFormat); fmt && fmt->bytesPerBlock && Hyprgraphics::Egl::pixelsPerBlock(fmt) == 1)
            return fmt->bytesPerBlock;
        return 4;
    }
}

SSubtreeSurfaceFingerprint Render::fingerprintSubtreeSurface(const SP<CWLSurfaceResource>& surface, const Vector2D& localOffset) {
    SSubtreeSurfaceFingerprint fp;
    if (!surface)
        return fp;

    if (const auto& tex = surface->m_current.texture) {
        fp.texID      = tex->m_texID;
        fp.generation = tex->m_generation;
        fp.texType    = sc<uint8_t>(tex->m_type);
        fp.texOpaque  = tex->m_opaque;
    }
    fp.bufferSize     = surface->m_current.bufferSize;
    fp.surfaceSize    = surface->m_current.size;
    fp.localOffset    = localOffset;
    fp.transform      = sc<uint32_t>(surface->m_current.transform);
    fp.bufferScale    = surface->m_current.scale;
    fp.hasSource      = surface->m_current.viewport.hasSource;
    fp.viewportSource = surface->m_current.viewport.source;
    fp.hasDest        = surface->m_current.viewport.hasDestination;
    fp.viewportDest   = surface->m_current.viewport.destination;
    fp.imageDescId    = surface->m_current.imageDescriptionId;

    if (const auto wlSurface = Desktop::View::CWLSurface::fromResource(surface)) {
        fp.alphaModifier  = wlSurface->m_alphaModifier;
        fp.overallOpacity = wlSurface->m_overallOpacity;
    }
    return fp;
}

uint64_t Render::computeSubtreeContentHash(const SSubtreeContentInput& input) {
    uint64_t h = BH::SEED;

    BH::mix(h, sc<uint64_t>(input.surfaces.size()));
    for (const auto& s : input.surfaces) {
        BH::mix(h, s.texID);
        BH::mix(h, s.generation);
        BH::mix(h, (sc<uint64_t>(s.texType) << 1) | (s.texOpaque ? 1ULL : 0ULL));
        mixVec2(h, s.bufferSize);
        mixVec2(h, s.surfaceSize);
        mixVec2(h, s.localOffset);
        BH::mix(h, (sc<uint64_t>(s.transform) << 32) | sc<uint32_t>(s.bufferScale));
        BH::mix(h, (s.hasSource ? 1ULL : 0ULL) | (s.hasDest ? 2ULL : 0ULL));
        if (s.hasSource)
            BH::mixBox(h, s.viewportSource);
        if (s.hasDest)
            mixVec2(h, s.viewportDest);
        BH::mix(h, s.imageDescId);
        mixNormalizedFloat(h, s.alphaModifier);
        mixNormalizedFloat(h, s.overallOpacity);
    }

    BH::mix(h, sc<uint64_t>(input.decorations.size()));
    for (const auto& d : input.decorations) {
        BH::mix(h, sc<uint64_t>(sc<uint8_t>(d.type)));
        BH::mix(h, d.stateHash);
    }

    mixVec2(h, input.windowSize);
    mixVec2(h, input.reportedSize);
    mixVec2(h, input.canvasLocalOrigin);
    mixVec2(h, input.currentBoxLocalOrigin);
    BH::mix(h, input.hasClientCrop ? 1ULL : 0ULL);
    if (input.hasClientCrop)
        BH::mixBox(h, input.clientCrop);
    BH::mixBox(h, input.effectiveClientGeom);

    mixNormalizedFloat(h, input.alpha);
    mixNormalizedFloat(h, input.fadeAlpha);
    mixNormalizedFloat(h, input.dimPercent);
    mixNormalizedFloat(h, input.notRespondingTint);
    BH::mixRadii(h, input.rounding);
    BH::mixRadii(h, input.surfaceRounding);
    mixNormalizedFloat(h, input.roundingPower);

    const uint64_t flags = (input.active ? 1ULL : 0ULL) | (input.decorated ? 2ULL : 0ULL) | (input.fullscreen ? 4ULL : 0ULL) | (input.opaqueRule ? 8ULL : 0ULL) |
        (input.rgbxRule ? 16ULL : 0ULL) | (input.nearestNeighbor ? 32ULL : 0ULL) | (input.animatingIn ? 64ULL : 0ULL) | (input.stretchForSizeAnim ? 128ULL : 0ULL) |
        (input.sizeAnimating ? 256ULL : 0ULL) | (input.hasBlur ? 512ULL : 0ULL) | (input.needsMatte ? 1024ULL : 0ULL);
    BH::mix(h, flags);

    if (input.needsMatte) {
        BH::mixBox(h, input.matteLocalBox);
        BH::mixRadii(h, input.matteRound);
        mixNormalizedFloat(h, input.matteRoundingPower);
    }

    BH::mix(h, input.targetImageDescId);
    return h;
}

size_t SSubtreeCacheKeyHash::operator()(const SSubtreeCacheKey& key) const noexcept {
    uint64_t h = BH::SEED;
    BH::mix(h, key.contentHash);
    BH::mix(h, sc<uint64_t>(std::llround(key.targetPixelSize.x)));
    BH::mix(h, sc<uint64_t>(std::llround(key.targetPixelSize.y)));
    BH::mix(h, key.drmFormat);
    mixNormalizedFloat(h, key.monitorScale);
    return sc<size_t>(h);
}

CSubtreeCache::~CSubtreeCache() {
    clear();
}

SSubtreeCacheKey CSubtreeCache::normalizeKey(const SSubtreeCacheKey& key) {
    SSubtreeCacheKey out = key;
    out.targetPixelSize  = {std::round(key.targetPixelSize.x), std::round(key.targetPixelSize.y)};
    if (out.monitorScale == 0.F)
        out.monitorScale = 0.F;
    return out;
}

size_t CSubtreeCache::estimateEntryBytes(const Vector2D& targetPixelSize, uint32_t drmFormat, bool hasMatte) {
    if (!std::isfinite(targetPixelSize.x) || !std::isfinite(targetPixelSize.y))
        return 0;

    const double rw = std::round(targetPixelSize.x);
    const double rh = std::round(targetPixelSize.y);
    if (rw <= 0.0 || rh <= 0.0 || rw > std::numeric_limits<int>::max() || rh > std::numeric_limits<int>::max())
        return 0;

    const size_t w   = sc<size_t>(rw);
    const size_t h   = sc<size_t>(rh);
    const size_t bpp = bytesPerPixelForFormat(drmFormat);
    const size_t fbs = hasMatte ? 2 : 1;

    if (w > std::numeric_limits<size_t>::max() / h)
        return std::numeric_limits<size_t>::max();
    const size_t pixels = w * h;
    if (pixels > std::numeric_limits<size_t>::max() / (bpp * fbs))
        return std::numeric_limits<size_t>::max();
    return pixels * bpp * fbs;
}

void CSubtreeCache::releaseEntry(SSubtreeCacheEntry& entry, bool& eglCurrent) {
    const bool willReleaseFB    = entry.fb && entry.fb.strongRef() == 1;
    const bool willReleaseMatte = entry.matteFB && entry.matteFB.strongRef() == 1;
    if ((willReleaseFB || willReleaseMatte) && !eglCurrent && Render::GL::gl()) {
        Render::GL::gl()->makeEGLCurrent();
        eglCurrent = true;
    }

    if (entry.fb) {
        if (willReleaseFB)
            entry.fb->release();
        entry.fb.reset();
    }
    if (entry.matteFB) {
        if (willReleaseMatte)
            entry.matteFB->release();
        entry.matteFB.reset();
    }
}

void CSubtreeCache::evictToFit(size_t incomingBytes, bool& eglCurrent) {
    while (!m_slots.empty() && (m_slots.size() >= MAX_ENTRIES || m_totalBytes + incomingBytes > MAX_BYTES)) {
        auto victim = std::min_element(m_slots.begin(), m_slots.end(), [](const SSlot& a, const SSlot& b) {
            if (a.entry.lastUsedFrame != b.entry.lastUsedFrame)
                return a.entry.lastUsedFrame < b.entry.lastUsedFrame;
            return a.accessOrder < b.accessOrder;
        });

        m_totalBytes -= victim->entry.estimatedBytes;
        releaseEntry(victim->entry, eglCurrent);
        m_slots.erase(victim);
    }
}

SSubtreeCacheEntry* CSubtreeCache::find(const void* ownerKey, const SSubtreeCacheKey& key, uint64_t frameIndex) {
    if (!ownerKey)
        return nullptr;

    const auto normKey = normalizeKey(key);
    for (auto& slot : m_slots) {
        if (slot.owner != ownerKey)
            continue;

        if (slot.entry.key == normKey && slot.entry.fb && slot.entry.fb->isAllocated()) {
            slot.entry.lastUsedFrame = frameIndex;
            slot.accessOrder         = ++m_accessClock;
            return &slot.entry;
        }
        return nullptr;
    }
    return nullptr;
}

bool CSubtreeCache::takeReusable(const void* ownerKey, const Vector2D& targetPixelSize, uint32_t drmFormat, bool needMatte, SP<IFramebuffer>& outFB,
                                 SP<IFramebuffer>& outMatteFB) {
    if (!ownerKey)
        return false;

    const Vector2D normSize = {std::round(targetPixelSize.x), std::round(targetPixelSize.y)};
    for (auto it = m_slots.begin(); it != m_slots.end(); ++it) {
        if (it->owner != ownerKey)
            continue;

        auto& entry = it->entry;
        if (entry.key.targetPixelSize != normSize || entry.key.drmFormat != drmFormat || !entry.fb || !entry.fb->isAllocated() || entry.fb.strongRef() != 1)
            return false;

        if (needMatte && (!entry.matteFB || !entry.matteFB->isAllocated() || entry.matteFB.strongRef() != 1))
            return false;

        outFB = std::move(entry.fb);
        if (needMatte)
            outMatteFB = std::move(entry.matteFB);
        else {
            outMatteFB.reset();
            bool eglCurrent = false;
            releaseEntry(entry, eglCurrent);
        }

        m_totalBytes -= entry.estimatedBytes;
        m_slots.erase(it);
        return true;
    }
    return false;
}

bool CSubtreeCache::store(const void* ownerKey, const SSubtreeCacheKey& key, SP<IFramebuffer> fb, SP<IFramebuffer> matteFB, uint64_t frameIndex) {
    if (!ownerKey || !fb || !fb->isAllocated())
        return false;
    if (matteFB && !matteFB->isAllocated())
        return false;

    const auto   normKey       = normalizeKey(key);
    const size_t incomingBytes = estimateEntryBytes(normKey.targetPixelSize, normKey.drmFormat, matteFB != nullptr);
    if (incomingBytes == 0 || incomingBytes > MAX_BYTES) {
        invalidate(ownerKey);
        return false;
    }

    bool eglCurrent = false;
    for (auto it = m_slots.begin(); it != m_slots.end(); ++it) {
        if (it->owner != ownerKey)
            continue;

        m_totalBytes -= it->entry.estimatedBytes;
        if (it->entry.fb == fb)
            it->entry.fb.reset();
        if (it->entry.matteFB == matteFB)
            it->entry.matteFB.reset();
        releaseEntry(it->entry, eglCurrent);
        m_slots.erase(it);
        break;
    }

    evictToFit(incomingBytes, eglCurrent);

    m_slots.push_back(SSlot{
        .owner = ownerKey,
        .entry =
            SSubtreeCacheEntry{
                .key            = normKey,
                .fb             = std::move(fb),
                .matteFB        = std::move(matteFB),
                .lastUsedFrame  = frameIndex,
                .estimatedBytes = incomingBytes,
            },
        .accessOrder = ++m_accessClock,
    });
    m_totalBytes += incomingBytes;
    return true;
}

void CSubtreeCache::invalidate(const void* ownerKey) {
    if (!ownerKey)
        return;

    bool eglCurrent = false;
    for (auto it = m_slots.begin(); it != m_slots.end(); ++it) {
        if (it->owner != ownerKey)
            continue;

        m_totalBytes -= it->entry.estimatedBytes;
        releaseEntry(it->entry, eglCurrent);
        m_slots.erase(it);
        return;
    }
}

void CSubtreeCache::pruneUnused(uint64_t currentFrame, uint64_t maxIdleFrames) {
    bool eglCurrent = false;
    std::erase_if(m_slots, [&](SSlot& slot) {
        if (currentFrame > slot.entry.lastUsedFrame && (currentFrame - slot.entry.lastUsedFrame) > maxIdleFrames) {
            m_totalBytes -= slot.entry.estimatedBytes;
            releaseEntry(slot.entry, eglCurrent);
            return true;
        }
        return false;
    });
}

void CSubtreeCache::clear() {
    bool eglCurrent = false;
    for (auto& slot : m_slots)
        releaseEntry(slot.entry, eglCurrent);
    m_slots.clear();
    m_totalBytes = 0;
}

size_t CSubtreeCache::entryCount() const {
    return m_slots.size();
}

size_t CSubtreeCache::totalBytes() const {
    return m_totalBytes;
}

CSceneResources::CSceneResources(PHLMONITORREF monitor) : m_monitor(monitor) {
    if (Event::bus() && !m_monitor.expired()) {
        m_listeners.renderStage = Event::bus()->m_events.render.stage.listen([this](const Event::SRenderStageEvent& event) {
            if (event.stage == RENDER_BEGIN && event.monitor && event.monitor == m_monitor.lock())
                advanceSubtreeFrame();
        });
        m_listeners.windowClose = Event::bus()->m_events.window.close.listen([this](PHLWINDOW window) {
            if (window)
                m_subtreeCache.invalidate(window.get());
        });
        m_listeners.windowDestroy = Event::bus()->m_events.window.destroy.listen([this](PHLWINDOWREF window) {
            if (const void* key = window.get() ? static_cast<const void*>(window.get()) : window.m_data)
                m_subtreeCache.invalidate(key);
        });
        if (const auto mon = m_monitor.lock()) {
            m_listeners.dpmsChanged = mon->m_events.dpmsChanged.listen([this] {
                if (const auto m = m_monitor.lock(); m && !m->m_dpmsStatus)
                    m_subtreeCache.clear();
            });
        }
    }
}

CSceneResources::CSceneResources(SP<IFramebuffer> blurFramebuffer, std::optional<SSceneBufferDescription> bufferDescription) :
    m_blurFramebuffer(std::move(blurFramebuffer)), m_bufferDescription(std::move(bufferDescription)), m_isolated(true) {
    ;
}

CSceneResources::~CSceneResources() {
    m_listeners = {};
    m_subtreeCache.clear();
    if (m_blurFramebuffer && Render::GL::gl())
        Render::GL::gl()->makeEGLCurrent();
}

bool CSceneResources::isolated() const {
    return m_isolated;
}

const std::optional<SSceneBufferDescription>& CSceneResources::bufferDescription() const {
    return m_bufferDescription;
}

bool CSceneResources::prepare(const Vector2D& size, DRMFormat format, NColorManagement::PImageDescription description) {
    if (!m_isolated)
        return false;

    m_subtreeCache.clear();
    m_dirty    = true;
    m_queued   = false;
    m_valid    = false;
    m_prepared = false;
    if (m_bufferDescription) {
        format      = m_bufferDescription->format;
        description = m_bufferDescription->imageDescription;
        if (!description)
            return false;
    }

    const auto validDimension = [](double value) { return std::isfinite(value) && value > 0 && value <= std::numeric_limits<int>::max() && std::floor(value) == value; };
    if (!m_blurFramebuffer || !validDimension(size.x) || !validDimension(size.y) || !Hyprgraphics::Egl::getPixelFormatFromDRM(format))
        return false;

    m_blurFramebuffer->disableMirror();
    if (!m_blurFramebuffer->alloc(sc<int>(size.x), sc<int>(size.y), format))
        return false;

    m_blurFramebuffer->setImageDescription(description);
    m_prepared = true;
    return true;
}

SP<IFramebuffer> CSceneResources::blurFramebuffer() const {
    if (m_isolated)
        return m_blurFramebuffer;
    return m_monitor ? m_monitor->resources()->m_blurFB : nullptr;
}

SP<ITexture> CSceneResources::blurTexture() const {
    if (m_isolated && !m_valid)
        return nullptr;
    const auto FB = blurFramebuffer();
    return FB ? FB->getTexture() : nullptr;
}

bool CSceneResources::blurDirty() const {
    return m_isolated ? m_dirty : m_monitor && m_monitor->m_blurFBDirty;
}

bool CSceneResources::canPrecomputeBlur() const {
    const auto FB = blurFramebuffer();
    if (m_isolated)
        return m_prepared && FB && FB->isAllocated();
    return FB != nullptr;
}

SP<IFramebuffer> CSceneResources::prepareWorkBuffer(SP<IFramebuffer> framebuffer) const {
    if (!framebuffer)
        return nullptr;
    if (m_isolated)
        framebuffer->disableMirror();
    return framebuffer->isAllocated() ? framebuffer : nullptr;
}

void CSceneResources::setBlurDirty(bool dirty) {
    if (m_isolated) {
        m_dirty = dirty;
        if (dirty)
            m_valid = false;
    } else if (m_monitor)
        m_monitor->m_blurFBDirty = dirty;
}

bool CSceneResources::blurQueued() const {
    return m_isolated ? m_queued : m_monitor && m_monitor->m_blurFBShouldRender;
}

void CSceneResources::setBlurQueued(bool queued) {
    if (m_isolated)
        m_queued = queued;
    else if (m_monitor)
        m_monitor->m_blurFBShouldRender = queued;
}

void CSceneResources::completePreBlur() {
    if (m_isolated) {
        if (!m_prepared || !m_blurFramebuffer || !m_blurFramebuffer->isAllocated())
            return;
        m_valid = true;
    }
    setBlurDirty(false);
    setBlurQueued(false);
}

CSubtreeCache& CSceneResources::subtreeCache() {
    return m_subtreeCache;
}

const CSubtreeCache& CSceneResources::subtreeCache() const {
    return m_subtreeCache;
}

uint64_t CSceneResources::subtreeFrameIndex() const {
    return m_subtreeFrameIndex;
}

void CSceneResources::advanceSubtreeFrame(uint64_t maxIdleFrames) {
    ++m_subtreeFrameIndex;
    m_subtreeCache.pruneUnused(m_subtreeFrameIndex, maxIdleFrames);
}
