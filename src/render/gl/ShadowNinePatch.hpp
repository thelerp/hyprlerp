#pragma once

#include "../../defines.hpp"
#include "../../helpers/math/CornerRadii.hpp"
#include "../Shader.hpp"

#include <GLES3/gl32.h>
#include <array>
#include <cstdint>
#include <list>
#include <vector>

class CHyprColor;

namespace Render {
    class CRenderContext;
}

namespace Render::GL {
    class CHyprOpenGLImpl;

    struct SShadowNinePatchVertex {
        float x = 0.F;
        float y = 0.F;
        float u = 0.F;
        float v = 0.F;
    };

    static_assert(sizeof(SShadowNinePatchVertex) == 4 * sizeof(float));

    struct SShadowNinePatchKey {
        int32_t rangeQ         = 0; // range * 16
        int32_t radiusQ        = 0; // uniform corner radius * 16
        int32_t roundingPowerQ = 0; // roundingPower * 100
        int32_t shadowPower    = 3; // 1..4
        bool    hasCutout      = false;
        int32_t cutoutInsetQ   = 0; // symmetric cutout inset * 16
        int32_t cutoutRadiusQ  = 0; // uniform cutout radius * 16

        bool    operator==(const SShadowNinePatchKey&) const = default;
    };

    struct SShadowNinePatchCutout {
        bool               enabled       = false;
        Vector2D           topLeft       = {};
        Vector2D           bottomRight   = {};
        Math::SCornerRadii radii         = {};
        float              roundingPower = 2.0F;
    };

    // Pure-CPU shadow evaluation matching shadow.glsl exactly for uniform-radius solid shadows.
    bool                 pointInShadowCutout(float pixX, float pixY, const SShadowNinePatchCutout& cutout);
    float                evaluateShadowNinePatchAlpha(float pixX, float pixY, float fullW, float fullH, float range, float radius, float roundingPower, int shadowPower,
                                                      bool hasCutout, float cutoutInset, float cutoutRadius);
    float                evaluateShadowNinePatchWithCutout(float pixX, float pixY, float fullW, float fullH, float range, float radius, float roundingPower, int shadowPower,
                                                           const SShadowNinePatchCutout& cutout);
    int                  computeShadowNinePatchTileSize(float range, float radius, bool hasCutout, float cutoutInset, float cutoutRadius);
    CBox                 computeShadowCutoutHollowBox(const SShadowNinePatchCutout& cutout);
    std::vector<uint8_t> rasterizeShadowNinePatch(const SShadowNinePatchKey& key, int& outTileSize, int& outTexSize);
    size_t               buildShadowNinePatchQuads(float boxW, float boxH, int tileSize, int texSize, bool includeCenter, std::array<SShadowNinePatchVertex, 54>& outVerts);
    size_t               buildShadowNinePatchQuadsWithHollow(float boxW, float boxH, int tileSize, int texSize, const CBox& hollowBox,
                                                             std::array<SShadowNinePatchVertex, 216>& outVerts);

    class CShadowNinePatchCache {
      public:
        static constexpr size_t MAX_ENTRIES   = 16;
        static constexpr int    MAX_TILE_SIZE = 256;

        bool                    draw(CHyprOpenGLImpl& gl, CRenderContext& ctx, const CBox& newBox, const std::array<GLfloat, 9>& glMatrix, const CRegion& drawRegion,
                                     const SShadowNinePatchKey& key, const CHyprColor& convertedColor, float finalAlpha, bool srgbPremultiply,
                                     const SShadowNinePatchCutout& cutout = {});
        void                    clear(CHyprOpenGLImpl* gl = nullptr);
        size_t                  size() const {
            return m_entries.size();
        }

      private:
        struct SEntry {
            SShadowNinePatchKey key;
            GLuint              tex      = 0;
            int                 tileSize = 0;
            int                 texSize  = 0;
        };

        bool        ensureShaders(bool needsCutout);
        SEntry*     getOrCreate(CHyprOpenGLImpl& gl, const SShadowNinePatchKey& key);

        std::list<SEntry> m_entries;
        SP<CShader>       m_shaderLinear;
        SP<CShader>       m_shaderSRGB;
        SP<CShader>       m_shaderCutoutLinear;
        SP<CShader>       m_shaderCutoutSRGB;
    };
}
