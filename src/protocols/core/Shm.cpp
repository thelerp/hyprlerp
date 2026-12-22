#include "Shm.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <csignal>
#include <fcntl.h>
#include <mutex>
#include <sys/mman.h>
#include <sys/stat.h>
#include <drm_fourcc.h>
#include "../../render/Texture.hpp"
#include "../types/WLBuffer.hpp"
#include "../../helpers/Format.hpp"
#include "../../render/Renderer.hpp"
#include <hyprgraphics/egl/Egl.hpp>

using namespace Hyprgraphics::Egl;
using namespace Hyprutils::OS;

namespace {
    constexpr size_t MAX_SHM_ACCESS_DEPTH = 8;

    struct SShmAccessEntry {
        void*                 data = nullptr;
        size_t                size = 0;
        volatile sig_atomic_t hit  = 0;
    };

    struct SShmAccessStack {
        std::array<SShmAccessEntry, MAX_SHM_ACCESS_DEPTH> entries{};
        volatile size_t                                   depth = 0;
    };

    thread_local SShmAccessStack t_shmAccessStack;
    struct sigaction             g_prevSigbusAction{};
    bool                         g_sigbusInstalled = false;
    std::mutex                   g_sigbusInstallMutex;

    void                         shmSigbusHandler(int sig, siginfo_t* info, void* ucontext) {
        const size_t depth = t_shmAccessStack.depth;
        if (info && depth > 0) {
            const uintptr_t faultAddr = rc<uintptr_t>(info->si_addr);
            const size_t    limit     = std::min(depth, MAX_SHM_ACCESS_DEPTH);
            for (size_t i = limit; i > 0; --i) {
                auto& entry = t_shmAccessStack.entries[i - 1];
                if (!entry.data || entry.data == MAP_FAILED || entry.size == 0)
                    continue;

                const uintptr_t base = rc<uintptr_t>(entry.data);
                if (faultAddr >= base && faultAddr < base + entry.size) {
                    void* remapped = mmap(entry.data, entry.size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS, -1, 0);
                    if (remapped != MAP_FAILED) {
                        entry.hit = 1;
                        return;
                    }
                    break;
                }
            }
        }

        if ((g_prevSigbusAction.sa_flags & SA_SIGINFO) && g_prevSigbusAction.sa_sigaction && g_prevSigbusAction.sa_sigaction != shmSigbusHandler) {
            g_prevSigbusAction.sa_sigaction(sig, info, ucontext);
            return;
        }

        if (!(g_prevSigbusAction.sa_flags & SA_SIGINFO) && g_prevSigbusAction.sa_handler != SIG_DFL && g_prevSigbusAction.sa_handler != SIG_IGN) {
            g_prevSigbusAction.sa_handler(sig);
            return;
        }

        signal(sig, SIG_DFL);
        raise(sig);
    }
}

void Shm::installSigbusHandler(bool reinstall) {
    std::lock_guard<std::mutex> lock(g_sigbusInstallMutex);
    if (g_sigbusInstalled && !reinstall)
        return;

    struct sigaction current{};
    if (sigaction(SIGBUS, nullptr, &current) == 0) {
        const bool isOurs = (current.sa_flags & SA_SIGINFO) && current.sa_sigaction == shmSigbusHandler;
        if (!isOurs)
            g_prevSigbusAction = current;
    }

    struct sigaction sa{};
    sa.sa_sigaction = shmSigbusHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;

    if (sigaction(SIGBUS, &sa, nullptr) == 0)
        g_sigbusInstalled = true;
}

void Shm::beginShmAccess(const SP<CSHMPool>& pool) {
    if (!pool || pool->m_sealedShrink || !pool->m_data || pool->m_data == MAP_FAILED || pool->m_size == 0)
        return;

    installSigbusHandler(false);

    if (t_shmAccessStack.depth < MAX_SHM_ACCESS_DEPTH) {
        t_shmAccessStack.entries[t_shmAccessStack.depth] = SShmAccessEntry{
            .data = pool->m_data,
            .size = pool->m_size,
            .hit  = 0,
        };
    }
    std::atomic_signal_fence(std::memory_order_seq_cst);
    t_shmAccessStack.depth = t_shmAccessStack.depth + 1;
    std::atomic_signal_fence(std::memory_order_seq_cst);
}

bool Shm::endShmAccess() {
    if (t_shmAccessStack.depth == 0)
        return false;

    std::atomic_signal_fence(std::memory_order_seq_cst);
    t_shmAccessStack.depth = t_shmAccessStack.depth - 1;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    if (t_shmAccessStack.depth >= MAX_SHM_ACCESS_DEPTH)
        return false;

    const bool hit = t_shmAccessStack.entries[t_shmAccessStack.depth].hit != 0;
    t_shmAccessStack.entries[t_shmAccessStack.depth] = SShmAccessEntry{};
    return hit;
}

CWLSHMBuffer::CWLSHMBuffer(WP<CWLSHMPoolResource> pool_, uint32_t id, int32_t offset_, const Vector2D& size_, int32_t stride_, uint32_t fmt_) {
    if UNLIKELY (!pool_)
        return;

    if UNLIKELY (!pool_->m_pool || pool_->m_pool->m_data == MAP_FAILED)
        return;

    size     = size_;
    m_pool   = pool_->m_pool;
    m_stride = stride_;
    m_fmt    = fmt_;
    m_offset = offset_;
    m_opaque = isDrmFormatOpaque(NFormatUtils::shmToDRM(fmt_));

    m_resource = CWLBufferResource::create(makeShared<CWlBuffer>(pool_->m_resource->client(), 1, id));

    m_listeners.bufferResourceDestroy = events.destroy.listen([this] {
        m_listeners.bufferResourceDestroy.reset();
        PROTO::shm->destroyResource(this);
    });
}

CWLSHMBuffer::~CWLSHMBuffer() {
    if (m_resource)
        m_resource->sendRelease();
}

Aquamarine::eBufferCapability CWLSHMBuffer::caps() {
    return Aquamarine::eBufferCapability::BUFFER_CAPABILITY_DATAPTR;
}

Aquamarine::eBufferType CWLSHMBuffer::type() {
    return Aquamarine::eBufferType::BUFFER_TYPE_SHM;
}

bool CWLSHMBuffer::isSynchronous() {
    return true;
}

Aquamarine::SSHMAttrs CWLSHMBuffer::shm() {
    Aquamarine::SSHMAttrs attrs;
    attrs.success = true;
    attrs.fd      = m_pool->m_fd.get();
    attrs.format  = NFormatUtils::shmToDRM(m_fmt);
    attrs.size    = size;
    attrs.stride  = m_stride;
    attrs.offset  = m_offset;
    return attrs;
}

std::tuple<uint8_t*, uint32_t, size_t> CWLSHMBuffer::beginDataPtr(uint32_t flags) {
    if UNLIKELY (!m_pool || !m_pool->m_data || m_pool->m_data == MAP_FAILED || m_pool->m_size == 0)
        return {nullptr, m_fmt, 0};

    Shm::beginShmAccess(m_pool);
    return {sc<uint8_t*>(m_pool->m_data) + m_offset, m_fmt, sc<size_t>(m_stride) * sc<size_t>(size.y)};
}

void CWLSHMBuffer::endDataPtr() {
    if (!m_pool || m_pool->m_sealedShrink || !m_pool->m_data || m_pool->m_data == MAP_FAILED || m_pool->m_size == 0)
        return;

    if (Shm::endShmAccess()) {
        m_pool->m_sigbusHit = true;
        LOG(Log::ERR, "SIGBUS while accessing SHM buffer; client truncated backing fd");
        if (m_resource && m_resource->getResource())
            wl_resource_post_error(m_resource->getResource(), WL_SHM_ERROR_INVALID_FD, "SIGBUS while accessing SHM buffer");
    }
}

bool CWLSHMBuffer::good() {
    return m_resource && m_resource->good() && m_pool && m_pool->m_data != MAP_FAILED;
}

void CWLSHMBuffer::update(const CRegion& damage) {
    ;
}

CSHMPool::CSHMPool(CFileDescriptor fd_, size_t size_) : m_fd(std::move(fd_)), m_size(size_), m_data(mmap(nullptr, m_size, PROT_READ | PROT_WRITE, MAP_SHARED, m_fd.get(), 0)) {
#ifdef F_GET_SEALS
    if (m_fd.isValid()) {
        const int seals = fcntl(m_fd.get(), F_GET_SEALS);
        m_sealedShrink  = seals >= 0 && (seals & F_SEAL_SHRINK) != 0;
    }
#endif
}

CSHMPool::~CSHMPool() {
    if (m_data && m_data != MAP_FAILED)
        munmap(m_data, m_size);
}

bool CSHMPool::resize(size_t size_) {
    LOG(Log::DEBUG, "Resizing a SHM pool from {} to {}", m_size, size_);

    void* newData = mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_SHARED, m_fd.get(), 0);
    if UNLIKELY (newData == MAP_FAILED) {
        LOG(Log::ERR, "Couldn't mmap {} bytes from fd {} of shm client", size_, m_fd.get());
        return false;
    }

    if (m_data && m_data != MAP_FAILED)
        munmap(m_data, m_size);

    m_size = size_;
    m_data = newData;
    return true;
}

static int shmIsSizeValid(CFileDescriptor& fd, int32_t size) {
    if UNLIKELY (size <= 0)
        return 0;

    struct stat st;
    if UNLIKELY (fstat(fd.get(), &st) == -1) {
        LOG(Log::ERR, "Couldn't get stat for fd {} of shm client", fd.get());
        return 0;
    }

    return sc<size_t>(st.st_size) >= sc<size_t>(size);
}

CWLSHMPoolResource::CWLSHMPoolResource(UP<CWlShmPool>&& resource_, CFileDescriptor fd_, size_t size_) : m_resource(std::move(resource_)) {
    if UNLIKELY (!good())
        return;

    m_pool = makeShared<CSHMPool>(std::move(fd_), size_);

    m_resource->setDestroy([this](CWlShmPool* r) { PROTO::shm->destroyResource(this); });
    m_resource->setOnDestroy([this](CWlShmPool* r) { PROTO::shm->destroyResource(this); });

    m_resource->setResize([this](CWlShmPool* r, int32_t size_) {
        if UNLIKELY (size_ <= 0 || sc<size_t>(size_) < m_pool->m_size) {
            r->error(WL_SHM_ERROR_INVALID_FD, "Shrinking a shm pool is illegal");
            return;
        }
        if UNLIKELY (!shmIsSizeValid(m_pool->m_fd, size_)) {
            r->error(WL_SHM_ERROR_INVALID_STRIDE, "The pool size is invalid or the file is not big enough for it");
            return;
        }

        if UNLIKELY (!m_pool->resize(sc<size_t>(size_))) {
            r->error(WL_SHM_ERROR_INVALID_FD, "Couldn't mmap resized shm pool");
            return;
        }
    });

    m_resource->setCreateBuffer([this](CWlShmPool* r, uint32_t id, int32_t offset, int32_t w, int32_t h, int32_t stride, uint32_t fmt) {
        if UNLIKELY (!m_pool || m_pool->m_data == MAP_FAILED) {
            r->error(WL_SHM_ERROR_INVALID_FD, "The provided shm pool failed to allocate properly");
            return;
        }

        if UNLIKELY (std::ranges::find(PROTO::shm->m_shmFormats, fmt) == PROTO::shm->m_shmFormats.end()) {
            r->error(WL_SHM_ERROR_INVALID_FORMAT, "Format invalid");
            return;
        }

        if UNLIKELY (offset < 0 || w <= 0 || h <= 0 || stride <= 0) {
            r->error(WL_SHM_ERROR_INVALID_STRIDE, "Invalid stride, w, h, or offset");
            return;
        }

        if UNLIKELY (!NFormatUtils::isShmBufferLayoutValid(NFormatUtils::shmToDRM(fmt), {w, h}, stride, offset, m_pool->m_size)) {
            r->error(WL_SHM_ERROR_INVALID_STRIDE, "Buffer would exceed pool size or has an invalid stride");
            return;
        }

        const auto& RESOURCE = PROTO::shm->m_buffers.emplace_back(makeShared<CWLSHMBuffer>(m_self, id, offset, Vector2D{w, h}, stride, fmt));

        if UNLIKELY (!RESOURCE->good()) {
            r->noMemory();
            PROTO::shm->m_buffers.pop_back();
            return;
        }

        // append instance so that buffer knows its owner
        RESOURCE->m_resource->m_buffer = RESOURCE;
    });

    if UNLIKELY (m_pool->m_data == MAP_FAILED)
        m_resource->error(WL_SHM_ERROR_INVALID_FD, "Couldn't mmap from fd");
}

bool CWLSHMPoolResource::good() {
    return m_resource->resource();
}

CWLSHMResource::CWLSHMResource(UP<CWlShm>&& resource_) : m_resource(std::move(resource_)) {
    if UNLIKELY (!good())
        return;

    m_resource->setRelease([this](CWlShm* r) { PROTO::shm->destroyResource(this); });
    m_resource->setOnDestroy([this](CWlShm* r) { PROTO::shm->destroyResource(this); });

    m_resource->setCreatePool([](CWlShm* r, uint32_t id, int32_t fd, int32_t size) {
        CFileDescriptor poolFd{fd};

        // validate size and backing file before creating the pool resource, so a rejected pool is never added to m_pools
        if UNLIKELY (!shmIsSizeValid(poolFd, size)) {
            r->error(WL_SHM_ERROR_INVALID_STRIDE, "The pool size is invalid or the file is not big enough for it");
            return;
        }

        const auto& RESOURCE = PROTO::shm->m_pools.emplace_back(makeUnique<CWLSHMPoolResource>(makeUnique<CWlShmPool>(r->client(), r->version(), id), std::move(poolFd), size));

        if UNLIKELY (!RESOURCE->good()) {
            r->noMemory();
            PROTO::shm->m_pools.pop_back();
            return;
        }

        RESOURCE->m_self = RESOURCE;
    });

    // send a few supported formats. No need for any other I think?
    for (auto const& s : PROTO::shm->m_shmFormats) {
        m_resource->sendFormat(sc<wl_shm_format>(s));
    }
}

bool CWLSHMResource::good() {
    return m_resource->resource();
}

CWLSHMProtocol::CWLSHMProtocol(const wl_interface* iface, const int& ver, const std::string& name) : IWaylandProtocol(iface, ver, name) {
    ;
}

void CWLSHMProtocol::bindManager(wl_client* client, void* data, uint32_t ver, uint32_t id) {
    if (m_shmFormats.empty()) {
        m_shmFormats.push_back(WL_SHM_FORMAT_ARGB8888);
        m_shmFormats.push_back(WL_SHM_FORMAT_XRGB8888);

        static const std::array<DRMFormat, 6> supportedShmFourccFormats = {
            DRM_FORMAT_XBGR8888, DRM_FORMAT_ABGR8888, DRM_FORMAT_XRGB2101010, DRM_FORMAT_ARGB2101010, DRM_FORMAT_XBGR2101010, DRM_FORMAT_ABGR2101010,
        };

        for (auto const& fmt : supportedShmFourccFormats) {
            m_shmFormats.push_back(fmt);
        }
    }

    const auto& RESOURCE = m_managers.emplace_back(makeUnique<CWLSHMResource>(makeUnique<CWlShm>(client, ver, id)));

    if UNLIKELY (!RESOURCE->good()) {
        wl_client_post_no_memory(client);
        m_managers.pop_back();
        return;
    }
}

void CWLSHMProtocol::destroyResource(CWLSHMResource* resource) {
    std::erase_if(m_managers, [&](const auto& other) { return other.get() == resource; });
}

void CWLSHMProtocol::destroyResource(CWLSHMPoolResource* resource) {
    std::erase_if(m_pools, [&](const auto& other) { return other.get() == resource; });
}

void CWLSHMProtocol::destroyResource(CWLSHMBuffer* resource) {
    std::erase_if(m_buffers, [&](const auto& other) { return other.get() == resource; });
}
