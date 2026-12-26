#include <gtest/gtest.h>

#include <drm_fourcc.h>
#include <protocols/types/Buffer.hpp>
#include <protocols/types/SurfaceState.hpp>
#include <render/Texture.hpp>
#include <screenshare/ScreenshareManager.hpp>

namespace {
    class CCursorshareTestBuffer : public IHLBuffer {
      public:
        CCursorshareTestBuffer(const Vector2D& bufSize, uint32_t fmt, bool dma = false, bool validAttrs = true) : m_format(fmt), m_dma(dma), m_validAttrs(validAttrs) {
            size = bufSize;
        }

        Aquamarine::eBufferCapability caps() override {
            return Aquamarine::BUFFER_CAPABILITY_NONE;
        }
        Aquamarine::eBufferType type() override {
            return m_dma ? Aquamarine::BUFFER_TYPE_DMABUF : Aquamarine::BUFFER_TYPE_SHM;
        }
        void update(const CRegion&) override {}
        bool isSynchronous() override {
            return !m_dma;
        }
        bool good() override {
            return true;
        }
        void                  sendRelease() override {}

        Aquamarine::SSHMAttrs shm() override {
            if (!m_validAttrs || m_dma)
                return {};
            return {.success = true, .fd = -1, .format = m_format, .size = size, .stride = sc<int>(size.x) * 4};
        }

        Aquamarine::SDMABUFAttrs dmabuf() override {
            Aquamarine::SDMABUFAttrs attrs;
            attrs.success = m_validAttrs && m_dma;
            attrs.size    = size;
            attrs.format  = m_format;
            return attrs;
        }

      private:
        uint32_t m_format     = DRM_FORMAT_ARGB8888;
        bool     m_dma        = false;
        bool     m_validAttrs = true;
    };

    class CCursorshareTestTexture : public Render::ITexture {
      public:
        CCursorshareTestTexture(const Vector2D& texSize, uint32_t drmFormat = DRM_FORMAT_INVALID) {
            m_size      = texSize;
            m_drmFormat = drmFormat;
        }

        bool ok() override {
            return true;
        }
        void setTexParameter(GLenum, GLint) override {}
        void allocate(const Vector2D&, uint32_t) override {}
        void update(uint32_t, uint8_t*, uint32_t, const CRegion&) override {}
    };
}

TEST(CursorshareConstraints, ResolvesThemeShmBufferCursor) {
    SP<Aquamarine::IBuffer> buf = makeShared<CCursorshareTestBuffer>(Vector2D{32, 32}, DRM_FORMAT_ARGB8888, false);

    const auto              res = Screenshare::CCursorshareSession::resolveConstraints(buf, nullptr, nullptr, {32, 32}, {4, 6});
    EXPECT_TRUE(res.valid);
    EXPECT_EQ(res.format, DRM_FORMAT_ARGB8888);
    EXPECT_EQ(res.bufferSize, Vector2D(32, 32));
    EXPECT_EQ(res.hotspot, Vector2D(4, 6));
}

TEST(CursorshareConstraints, ResolvesThemeDmabufBufferAndFallsBackToBufferSize) {
    SP<Aquamarine::IBuffer> buf = makeShared<CCursorshareTestBuffer>(Vector2D{48, 48}, DRM_FORMAT_ABGR8888, true);

    const auto              res = Screenshare::CCursorshareSession::resolveConstraints(buf, nullptr, nullptr, {0, 0}, {8, 10});
    EXPECT_TRUE(res.valid);
    EXPECT_EQ(res.format, DRM_FORMAT_ABGR8888);
    EXPECT_EQ(res.bufferSize, Vector2D(48, 48));
    EXPECT_EQ(res.hotspot, Vector2D(8, 10));
}

TEST(CursorshareConstraints, ResolvesClientSurfaceWithShmBuffer) {
    SP<IHLBuffer> buf = makeShared<CCursorshareTestBuffer>(Vector2D{24, 24}, DRM_FORMAT_XRGB8888, false);
    SSurfaceState state;
    state.buffer     = CHLBufferReference{buf};
    state.bufferSize = {24, 24};

    const auto res = Screenshare::CCursorshareSession::resolveConstraints(nullptr, nullptr, &state, {24, 24}, {2, 3});
    EXPECT_TRUE(res.valid);
    EXPECT_EQ(res.format, DRM_FORMAT_XRGB8888);
    EXPECT_EQ(res.bufferSize, Vector2D(24, 24));
    EXPECT_EQ(res.hotspot, Vector2D(2, 3));
}

TEST(CursorshareConstraints, ResolvesClientSurfaceWithDmabufBuffer) {
    SP<IHLBuffer> buf = makeShared<CCursorshareTestBuffer>(Vector2D{64, 64}, DRM_FORMAT_ABGR8888, true);
    SSurfaceState state;
    state.buffer     = CHLBufferReference{buf};
    state.bufferSize = {64, 64};

    const auto res = Screenshare::CCursorshareSession::resolveConstraints(nullptr, nullptr, &state, {64, 64}, {12, 14});
    EXPECT_TRUE(res.valid);
    EXPECT_EQ(res.format, DRM_FORMAT_ABGR8888);
    EXPECT_EQ(res.bufferSize, Vector2D(64, 64));
    EXPECT_EQ(res.hotspot, Vector2D(12, 14));
}

TEST(CursorshareConstraints, ResolvesClientSurfaceAfterSynchronousBufferDrop) {
    // Synchronous SHM buffers are dropped after uploading to m_current.texture.
    SSurfaceState state;
    state.texture    = makeShared<CCursorshareTestTexture>(Vector2D{36, 36}, DRM_FORMAT_ABGR8888);
    state.bufferSize = {36, 36};

    const auto explicitFmt = Screenshare::CCursorshareSession::resolveConstraints(nullptr, nullptr, &state, {36, 36}, {5, 7});
    EXPECT_TRUE(explicitFmt.valid);
    EXPECT_EQ(explicitFmt.format, DRM_FORMAT_ABGR8888);
    EXPECT_EQ(explicitFmt.bufferSize, Vector2D(36, 36));
    EXPECT_EQ(explicitFmt.hotspot, Vector2D(5, 7));

    // When the uploaded texture has no DRM format recorded, default to ARGB8888.
    SSurfaceState defaultFmtState;
    defaultFmtState.texture = makeShared<CCursorshareTestTexture>(Vector2D{28, 28}, DRM_FORMAT_INVALID);

    const auto fallbackFmt = Screenshare::CCursorshareSession::resolveConstraints(nullptr, nullptr, &defaultFmtState, {0, 0}, {1, 2});
    EXPECT_TRUE(fallbackFmt.valid);
    EXPECT_EQ(fallbackFmt.format, DRM_FORMAT_ARGB8888);
    EXPECT_EQ(fallbackFmt.bufferSize, Vector2D(28, 28));
    EXPECT_EQ(fallbackFmt.hotspot, Vector2D(1, 2));
}

TEST(CursorshareConstraints, RejectsHiddenOrEmptyCursor) {
    const auto hidden = Screenshare::CCursorshareSession::resolveConstraints(nullptr, nullptr, nullptr, {24, 24}, {0, 0});
    EXPECT_FALSE(hidden.valid);

    SSurfaceState emptySurface;
    const auto    uncommitted = Screenshare::CCursorshareSession::resolveConstraints(nullptr, nullptr, &emptySurface, {0, 0}, {0, 0});
    EXPECT_FALSE(uncommitted.valid);

    SP<Aquamarine::IBuffer> zeroBuf = makeShared<CCursorshareTestBuffer>(Vector2D{0, 0}, DRM_FORMAT_ARGB8888, false);
    const auto              zeroSz  = Screenshare::CCursorshareSession::resolveConstraints(zeroBuf, nullptr, nullptr, {0, 0}, {0, 0});
    EXPECT_FALSE(zeroSz.valid);
}
