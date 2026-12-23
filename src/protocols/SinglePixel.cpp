#include "SinglePixel.hpp"
#include "../desktop/view/LayerSurface.hpp"
#include <limits>
#include "render/Renderer.hpp"

static CHyprColor colorFromU32Channels(uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
    constexpr double MAX_U32 = sc<double>(std::numeric_limits<uint32_t>::max());
    return CHyprColor{sc<float>(r / MAX_U32), sc<float>(g / MAX_U32), sc<float>(b / MAX_U32), sc<float>(a / MAX_U32)};
}

CSinglePixelBuffer::CSinglePixelBuffer(uint32_t r, uint32_t g, uint32_t b, uint32_t a) :
    m_r(r), m_g(g), m_b(b), m_a(a), m_hyprColor(colorFromU32Channels(r, g, b, a)), m_color(m_hyprColor.getAsHex()) {
    m_opaque  = m_a == std::numeric_limits<uint32_t>::max();
    m_success = true;
    size      = {1, 1};
}

CSinglePixelBuffer::CSinglePixelBuffer(uint32_t id, wl_client* client, uint32_t r, uint32_t g, uint32_t b, uint32_t a) :
    m_r(r), m_g(g), m_b(b), m_a(a), m_hyprColor(colorFromU32Channels(r, g, b, a)), m_color(m_hyprColor.getAsHex()) {
    LOG(Log::DEBUG, "New single-pixel buffer with color 0x{:x}", m_color);

    m_opaque = m_a == std::numeric_limits<uint32_t>::max();

    m_texture = Render::renderer()->createTexture(DRM_FORMAT_ARGB8888, rc<uint8_t*>(&m_color), 4, Vector2D{1, 1});

    m_resource = CWLBufferResource::create(makeShared<CWlBuffer>(client, 1, id));

    m_success = m_texture->ok();

    size = {1, 1};

    if (!m_success)
        LOG(Log::ERR, "Failed creating a single pixel texture: null texture id");
}

CSinglePixelBuffer::~CSinglePixelBuffer() {
    if (m_resource)
        m_resource->sendRelease();
}

Aquamarine::eBufferCapability CSinglePixelBuffer::caps() {
    return Aquamarine::eBufferCapability::BUFFER_CAPABILITY_DATAPTR;
}

Aquamarine::eBufferType CSinglePixelBuffer::type() {
    return Aquamarine::eBufferType::BUFFER_TYPE_SHM;
}

bool CSinglePixelBuffer::isSynchronous() {
    return true;
}

void CSinglePixelBuffer::update(const CRegion& damage) {
    ;
}

Aquamarine::SDMABUFAttrs CSinglePixelBuffer::dmabuf() {
    return {.success = false};
}

std::tuple<uint8_t*, uint32_t, size_t> CSinglePixelBuffer::beginDataPtr(uint32_t flags) {
    return {rc<uint8_t*>(&m_color), DRM_FORMAT_ARGB8888, 4};
}

void CSinglePixelBuffer::endDataPtr() {
    ;
}

bool CSinglePixelBuffer::good() {
    return m_resource && m_resource->good();
}

bool CSinglePixelBuffer::isBlackOpaque() const {
    return m_r == 0 && m_g == 0 && m_b == 0 && m_a == std::numeric_limits<uint32_t>::max();
}

bool CSinglePixelBuffer::isTransparent() const {
    return m_a == 0;
}

CHyprColor CSinglePixelBuffer::color() const {
    return m_hyprColor;
}

CSinglePixelBufferResource::CSinglePixelBufferResource(uint32_t id, wl_client* client, uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
    m_buffer = makeShared<CSinglePixelBuffer>(id, client, r, g, b, a);

    if UNLIKELY (!m_buffer->good())
        return;

    m_buffer->m_resource->m_buffer = m_buffer;

    m_listeners.bufferResourceDestroy = m_buffer->events.destroy.listen([this] {
        m_listeners.bufferResourceDestroy.reset();
        PROTO::singlePixel->destroyResource(this);
    });
}

bool CSinglePixelBufferResource::good() {
    return m_buffer->good();
}

CSinglePixelBufferManagerResource::CSinglePixelBufferManagerResource(UP<CWpSinglePixelBufferManagerV1>&& resource_) : m_resource(std::move(resource_)) {
    if UNLIKELY (!good())
        return;

    m_resource->setDestroy([this](CWpSinglePixelBufferManagerV1* r) { PROTO::singlePixel->destroyResource(this); });
    m_resource->setOnDestroy([this](CWpSinglePixelBufferManagerV1* r) { PROTO::singlePixel->destroyResource(this); });

    m_resource->setCreateU32RgbaBuffer([this](CWpSinglePixelBufferManagerV1* res, uint32_t id, uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
        const auto& RESOURCE = PROTO::singlePixel->m_buffers.emplace_back(makeUnique<CSinglePixelBufferResource>(id, m_resource->client(), r, g, b, a));

        if UNLIKELY (!RESOURCE->good()) {
            res->noMemory();
            PROTO::singlePixel->m_buffers.pop_back();
            return;
        }
    });
}

bool CSinglePixelBufferManagerResource::good() {
    return m_resource->resource();
}

CSinglePixelProtocol::CSinglePixelProtocol(const wl_interface* iface, const int& ver, const std::string& name) : IWaylandProtocol(iface, ver, name) {
    ;
}

void CSinglePixelProtocol::bindManager(wl_client* client, void* data, uint32_t ver, uint32_t id) {
    const auto& RESOURCE = m_managers.emplace_back(makeUnique<CSinglePixelBufferManagerResource>(makeUnique<CWpSinglePixelBufferManagerV1>(client, ver, id)));

    if UNLIKELY (!RESOURCE->good()) {
        wl_client_post_no_memory(client);
        m_managers.pop_back();
        return;
    }
}

void CSinglePixelProtocol::destroyResource(CSinglePixelBufferManagerResource* res) {
    std::erase_if(m_managers, [&](const auto& other) { return other.get() == res; });
}

void CSinglePixelProtocol::destroyResource(CSinglePixelBufferResource* surf) {
    std::erase_if(m_buffers, [&](const auto& other) { return other.get() == surf; });
}
