#include "ScreenshareManager.hpp"
#include "../pointer/PointerManager.hpp"
#include "../protocols/core/Seat.hpp"
#include "../protocols/types/SurfaceState.hpp"
#include "../permissions/DynamicPermissionManager.hpp"
#include "../render/Renderer.hpp"
#include "../render/pass/ClearPassElement.hpp"
#include "../render/pass/TexPassElement.hpp"
#include <hyprgraphics/egl/Egl.hpp>

using namespace Hyprgraphics::Egl;
using namespace Screenshare;

namespace {
    DRMFormat resolveBufferFormat(const SP<Aquamarine::IBuffer>& buffer) {
        if (!buffer)
            return DRM_FORMAT_INVALID;

        if (const auto attrs = buffer->shm(); attrs.success)
            return attrs.format;

        if (const auto attrs = buffer->dmabuf(); attrs.success)
            return attrs.format;

        return DRM_FORMAT_INVALID;
    }
}

CCursorshareSession::CCursorshareSession(wl_client* client, WP<CWLPointerResource> pointer) : m_client(client), m_pointer(pointer) {
    m_listeners.pointerDestroyed = m_pointer->m_events.destroyed.listen([this] { stop(); });
    m_listeners.cursorChanged    = Pointer::mgr()->m_events.cursorChanged.listen([this] {
        calculateConstraints();
        m_events.constraintsChanged.emit();

        if (m_pendingFrame.pending) {
            const auto pendingBuf    = m_pendingFrame.buffer;
            const auto pendingFormat = resolveBufferFormat(pendingBuf);
            if (pendingBuf && (pendingBuf->size != m_bufferSize || pendingFormat != m_format)) {
                LOG(Log::DEBUG, "Cursor constraints changed while frame pending, failing frame with buffer constraints");
                auto callback = std::move(m_pendingFrame.callback);
                resetPendingFrame();
                if (callback)
                    callback(RESULT_BUFFER_CONSTRAINTS);
                return;
            }

            if (copy())
                return;

            LOG(Log::ERR, "Failed to copy cursor image for cursor share");
            auto callback = std::move(m_pendingFrame.callback);
            resetPendingFrame();
            if (callback)
                callback(RESULT_NOT_COPIED);
            return;
        }
    });

    calculateConstraints();
}

CCursorshareSession::~CCursorshareSession() {
    stop();
}

void CCursorshareSession::stop() {
    if (m_stopped)
        return;
    m_stopped = true;
    resetPendingFrame();
    m_events.stopped.emit();
}

void CCursorshareSession::resetPendingFrame() {
    m_pendingFrame.pending = false;
    m_pendingFrame.monitor.reset();
    m_pendingFrame.buffer.reset();
    m_pendingFrame.sourceBoxCallback = nullptr;
    m_pendingFrame.callback          = nullptr;
}

CCursorshareSession::SCursorConstraints CCursorshareSession::resolveConstraints(const SP<Aquamarine::IBuffer>& buffer, const SP<Render::ITexture>& bufferTex,
                                                                                const SSurfaceState* surfaceState, const Vector2D& size, const Vector2D& hotspot) {
    SCursorConstraints result;
    result.hotspot = hotspot;

    if (buffer) {
        result.format     = resolveBufferFormat(buffer);
        result.bufferSize = (size.x > 0 && size.y > 0) ? size : buffer->size;
        if (result.format == DRM_FORMAT_INVALID && bufferTex)
            result.format = bufferTex->m_drmFormat != DRM_FORMAT_INVALID ? bufferTex->m_drmFormat : DRM_FORMAT_ARGB8888;
        result.valid = result.format != DRM_FORMAT_INVALID && result.bufferSize.x > 0 && result.bufferSize.y > 0;
        return result;
    }

    if (surfaceState) {
        if (surfaceState->buffer)
            result.format = resolveBufferFormat(surfaceState->buffer.m_buffer);

        if (result.format == DRM_FORMAT_INVALID && surfaceState->texture)
            result.format = surfaceState->texture->m_drmFormat != DRM_FORMAT_INVALID ? surfaceState->texture->m_drmFormat : DRM_FORMAT_ARGB8888;

        Vector2D resolvedSize = size;
        if (resolvedSize.x <= 0 || resolvedSize.y <= 0) {
            if (surfaceState->bufferSize.x > 0 && surfaceState->bufferSize.y > 0)
                resolvedSize = surfaceState->bufferSize;
            else if (surfaceState->texture)
                resolvedSize = surfaceState->texture->m_size;
            else if (surfaceState->buffer)
                resolvedSize = surfaceState->buffer->size;
        }

        result.bufferSize = resolvedSize;
        result.valid      = result.format != DRM_FORMAT_INVALID && result.bufferSize.x > 0 && result.bufferSize.y > 0;
        return result;
    }

    return result;
}

void CCursorshareSession::calculateConstraints() {
    const auto& cursorImage = Pointer::mgr()->currentCursorImage();
    m_constraintsChanged    = true;

    const auto           surface      = cursorImage.surface.lock();
    const auto           surfaceRes   = surface ? surface->resource() : nullptr;
    const SSurfaceState* surfaceState = surfaceRes ? &surfaceRes->m_current : nullptr;
    const auto           constraints  = resolveConstraints(cursorImage.pBuffer, cursorImage.bufferTex, surfaceState, cursorImage.size, cursorImage.hotspot);

    // cursor is hidden or has no image yet, keep previous constraints and render 0 alpha
    if (!constraints.valid)
        return;

    m_format     = constraints.format;
    m_hotspot    = constraints.hotspot;
    m_bufferSize = constraints.bufferSize;
}

eScreenshareError CCursorshareSession::share(PHLMONITOR monitor, SP<IHLBuffer> buffer, FSourceBoxCallback sourceBoxCallback, FScreenshareCallback callback) {
    if (m_stopped || m_pointer.expired() || m_bufferSize == Vector2D(0, 0))
        return ERROR_STOPPED;

    if UNLIKELY (!buffer || !buffer->m_resource || !buffer->m_resource->good()) {
        LOG(Log::ERR, "Client requested sharing to an invalid buffer");
        return ERROR_NO_BUFFER;
    }

    if UNLIKELY (buffer->size != m_bufferSize) {
        LOG(Log::ERR, "Client requested sharing to an invalid buffer size");
        return ERROR_BUFFER_SIZE;
    }

    uint32_t bufFormat;
    if (buffer->dmabuf().success)
        bufFormat = buffer->dmabuf().format;
    else if (buffer->shm().success)
        bufFormat = buffer->shm().format;
    else {
        LOG(Log::ERR, "Client requested sharing to an invalid buffer");
        return ERROR_NO_BUFFER;
    }

    if (bufFormat != m_format) {
        LOG(Log::ERR, "Invalid format {} in {:x}", bufFormat, (uintptr_t)this);
        return ERROR_BUFFER_FORMAT;
    }

    m_pendingFrame.pending           = true;
    m_pendingFrame.monitor           = monitor;
    m_pendingFrame.buffer            = buffer;
    m_pendingFrame.sourceBoxCallback = sourceBoxCallback;
    m_pendingFrame.callback          = callback;

    // nothing changed, then delay copy until contraints changed
    if (!m_constraintsChanged)
        return ERROR_NONE;

    if (!copy()) {
        LOG(Log::ERR, "Failed to copy cursor image for cursor share");
        resetPendingFrame();
        return ERROR_UNKNOWN;
    }

    return ERROR_NONE;
}

void CCursorshareSession::render(Render::CRenderContext& ctx) {
    const auto PERM = Permissions::mgr()->clientPermissionMode(m_client, PERMISSION_TYPE_CURSOR_POS);

    Render::renderer()->prepareOffscreenRenderContext(ctx, m_bufferSize, true);

    const bool overlaps = Pointer::mgr()->getCursorBoxGlobal().overlaps(m_pendingFrame.sourceBoxCallback());
    const auto tex      = Pointer::mgr()->getCurrentCursorTexture();
    Render::renderer()->startRenderPass(ctx);
    if (PERM != PERMISSION_RULE_ALLOW_MODE_ALLOW || !overlaps) {
        // render black when not allowed
        Render::renderer()->draw(ctx, CClearPassElement::SClearData{Colors::BLACK});
    } else if (!tex) {
        // render clear when cursor is hidden
        Render::renderer()->draw(ctx, CClearPassElement::SClearData{{0, 0, 0, 0}});
    } else {
        // clear to transparent before drawing the cursor texture
        Render::renderer()->draw(ctx, CClearPassElement::SClearData{{0, 0, 0, 0}});
        // render cursor
        Render::renderer()->draw(ctx,
                                 CTexPassElement::SRenderData{
                                     .tex = tex,
                                     .box = {{}, tex->m_size},
                                 });
    }

    ctx.m_data.blockScreenShader = true;
}

bool CCursorshareSession::copy() {
    if (Render::renderer()->context().active())
        return false;

    if (!m_pendingFrame.callback || !m_pendingFrame.monitor || !m_pendingFrame.monitor->m_enabled || !m_pendingFrame.buffer || !m_pendingFrame.sourceBoxCallback)
        return false;

    if (m_pendingFrame.buffer->size != m_bufferSize) {
        LOG(Log::ERR, "Can't copy: buffer size mismatch");
        return false;
    }

    CRegion fakeDamage = {0, 0, INT16_MAX, INT16_MAX};
    if (auto attrs = m_pendingFrame.buffer->dmabuf(); attrs.success) {
        if (attrs.format != m_format) {
            LOG(Log::ERR, "Can't copy: invalid format");
            return false;
        }

        if (!Render::renderer()->beginRenderToBuffer(m_pendingFrame.monitor, fakeDamage, m_pendingFrame.buffer, true)) {
            LOG(Log::ERR, "Can't copy: failed to begin rendering to dmabuf");
            return false;
        }
        bool                      finishing = false;
        const Render::CScopeGuard cleanup([&] {
            if (!finishing)
                Render::renderer()->abortRender();
        });

        render(Render::renderer()->context());

        auto buffer   = m_pendingFrame.buffer;
        auto callback = m_pendingFrame.callback;
        resetPendingFrame();
        m_constraintsChanged = false;

        finishing = true;
        Render::renderer()->endRender([buffer = std::move(buffer), callback = std::move(callback)]() {
            (void)buffer;
            if (callback) {
                callback(RESULT_TIMESTAMP);
                callback(RESULT_COPIED);
            }
        });
    } else if (auto attrs = m_pendingFrame.buffer->shm(); attrs.success) {
        const auto PFORMAT = getPixelFormatFromDRM(m_format);

        if (attrs.format != m_format || !PFORMAT) {
            LOG(Log::ERR, "Can't copy: invalid format");
            return false;
        }

        auto outFB = Render::renderer()->createFB();
        if (!outFB || !outFB->alloc(m_bufferSize.x, m_bufferSize.y, m_format)) {
            LOG(Log::ERR, "Can't copy: failed to allocate cursor shm framebuffer");
            return false;
        }

        if (!Render::renderer()->beginFullFakeRender(m_pendingFrame.monitor, fakeDamage, outFB)) {
            LOG(Log::ERR, "Can't copy: failed to begin rendering to shm");
            return false;
        }
        bool                      finishing = false;
        const Render::CScopeGuard cleanup([&] {
            if (!finishing)
                Render::renderer()->abortRender();
        });

        render(Render::renderer()->context());

        finishing = true;
        Render::renderer()->endRender();
        Render::renderer()->syncPendingBufferUses();

        if (!outFB->readPixels(m_pendingFrame.buffer, 0, 0, m_bufferSize.x, m_bufferSize.y)) {
            LOG(Log::ERR, "Can't copy: failed to read cursor pixels to shm");
            return false;
        }

        auto callback = m_pendingFrame.callback;
        resetPendingFrame();
        m_constraintsChanged = false;

        if (callback) {
            callback(RESULT_TIMESTAMP);
            callback(RESULT_COPIED);
        }
    } else {
        LOG(Log::ERR, "Can't copy: invalid buffer type");
        return false;
    }

    return true;
}

DRMFormat CCursorshareSession::format() const {
    return m_format;
}

Vector2D CCursorshareSession::bufferSize() const {
    return m_bufferSize;
}

Vector2D CCursorshareSession::hotspot() const {
    return m_hotspot;
}
