#include "ShadowNinePatch.hpp"
#include "../Context.hpp"
#include "../OpenGL.hpp"
#include "../../helpers/Color.hpp"

#include <algorithm>
#include <cmath>
#include <string>

using namespace Render;
using namespace Render::GL;

namespace {
    float shadowFalloffCpu(float t, int shadowPower) {
        switch (shadowPower) {
            case 1: return t;
            case 2: return t * t;
            case 3: return t * t * t;
            case 4: {
                const float t2 = t * t;
                return t2 * t2;
            }
            default: return std::pow(t, sc<float>(shadowPower));
        }
    }

    float distanceWithRoundingCpu(float dx, float dy, float roundingPower) {
        if (std::abs(roundingPower - 2.0F) < 1e-3F)
            return std::hypot(dx, dy);
        return std::pow(std::pow(dx, roundingPower) + std::pow(dy, roundingPower), 1.0F / roundingPower);
    }

    float toLinearSRGB(float c) {
        if (c <= 0.0031308F * 12.92F)
            return c / 12.92F;
        return std::pow((c + 0.055F) / 1.055F, 2.4F);
    }

    const std::string NINE_PATCH_VERT = R"(#version 300 es
uniform mat3 proj;
layout(location = 0) in vec2 pos;
layout(location = 1) in vec2 texcoord;
out vec2 v_texcoord;
void main() {
    gl_Position = vec4(proj * vec3(pos, 1.0), 1.0);
    v_texcoord = texcoord;
}
)";

    const std::string NINE_PATCH_FRAG_LINEAR = R"(#version 300 es
precision highp float;
in vec2 v_texcoord;
uniform sampler2D tex;
uniform vec4 color;
layout(location = 0) out vec4 fragColor;
void main() {
    float a = texture(tex, v_texcoord).r * color.a;
    fragColor = vec4(color.rgb * a, a);
}
)";

    const std::string NINE_PATCH_FRAG_SRGB = R"(#version 300 es
precision highp float;
in vec2 v_texcoord;
uniform sampler2D tex;
uniform vec4 color;
layout(location = 0) out vec4 fragColor;
void main() {
    float a = texture(tex, v_texcoord).r * color.a;
    vec3 lin = color.rgb * a;
    vec3 srgb = mix(pow(max(lin, vec3(0.0)), vec3(1.0 / 2.4)) * 1.055 - 0.055, lin * 12.92, lessThanEqual(lin, vec3(0.0031308)));
    fragColor = vec4(srgb, a);
}
)";
}

int Render::GL::computeShadowNinePatchTileSize(float range, float radius, bool hasCutout, float cutoutInset, float cutoutRadius) {
    float extent = std::max(0.0F, range) + std::max(0.0F, radius);
    if (hasCutout)
        extent = std::max(extent, std::max(0.0F, cutoutInset) + std::max(0.0F, cutoutRadius));
    return std::max(1, sc<int>(std::ceil(extent)) + 1);
}

float Render::GL::evaluateShadowNinePatchAlpha(float pixX, float pixY, float fullW, float fullH, float range, float radius, float roundingPower, int shadowPower, bool hasCutout,
                                               float cutoutInset, float cutoutRadius) {
    if (range <= 0.0F)
        return 0.0F;

    if (hasCutout) {
        const float wTLX = cutoutInset;
        const float wTLY = cutoutInset;
        const float wBRX = fullW - cutoutInset;
        const float wBRY = fullH - cutoutInset;
        if (pixX >= wTLX && pixX <= wBRX && pixY >= wTLY && pixY <= wBRY) {
            const float halfW = (wBRX - wTLX) * 0.5F;
            const float halfH = (wBRY - wTLY) * 0.5F;
            const float r     = std::min(cutoutRadius, std::min(halfW, halfH));
            if (r <= 0.0F)
                return 0.0F;
            const float relX = pixX - (wTLX + wBRX) * 0.5F;
            const float relY = pixY - (wTLY + wBRY) * 0.5F;
            const float dx   = std::abs(relX) - (halfW - r);
            const float dy   = std::abs(relY) - (halfH - r);
            if (dx <= 0.0F || dy <= 0.0F || distanceWithRoundingCpu(dx, dy, roundingPower) <= r)
                return 0.0F;
        }
    }

    const float halfBoxW   = (fullW - 2.0F * range) * 0.5F;
    const float halfBoxH   = (fullH - 2.0F * range) * 0.5F;
    const float clampedR   = std::min(std::max(0.0F, radius), std::max(0.0F, std::min(halfBoxW, halfBoxH)));
    const float relX       = pixX - fullW * 0.5F;
    const float relY       = pixY - fullH * 0.5F;
    const float cornerHalfX = halfBoxW - clampedR;
    const float cornerHalfY = halfBoxH - clampedR;
    const float cornerDX   = std::abs(relX) - cornerHalfX;
    const float cornerDY   = std::abs(relY) - cornerHalfY;

    if (cornerDX > 0.0F && cornerDY > 0.0F) {
        const float falloffRadius = range + clampedR;
        const float dist          = distanceWithRoundingCpu(cornerDX, cornerDY, roundingPower);
        if (dist > falloffRadius)
            return 0.0F;
        if (dist > falloffRadius - range)
            return shadowFalloffCpu((falloffRadius - dist) / range, shadowPower);
        return 1.0F;
    }

    const float edgeDistX = std::min(pixX, fullW - pixX);
    const float edgeDistY = std::min(pixY, fullH - pixY);
    const float smallest  = std::min(edgeDistX, edgeDistY);
    if (smallest < range)
        return shadowFalloffCpu(std::max(0.0F, smallest) / range, shadowPower);
    return 1.0F;
}

std::vector<uint8_t> Render::GL::rasterizeShadowNinePatch(const SShadowNinePatchKey& key, int& outTileSize, int& outTexSize) {
    const float range         = sc<float>(key.rangeQ) / 16.0F;
    const float radius        = sc<float>(key.radiusQ) / 16.0F;
    const float roundingPower = sc<float>(key.roundingPowerQ) / 100.0F;
    const float cutoutInset   = sc<float>(key.cutoutInsetQ) / 16.0F;
    const float cutoutRadius  = sc<float>(key.cutoutRadiusQ) / 16.0F;

    outTileSize = computeShadowNinePatchTileSize(range, radius, key.hasCutout, cutoutInset, cutoutRadius);
    outTexSize  = 2 * outTileSize + 1;

    std::vector<uint8_t> pixels(sc<size_t>(outTexSize) * sc<size_t>(outTexSize), 0);
    const float          fullS = sc<float>(outTexSize);

    // Exploit 4-way symmetry: evaluate top-left quadrant + center cross and mirror to all 4 quadrants.
    for (int y = 0; y <= outTileSize; ++y) {
        const int   my   = outTexSize - 1 - y;
        const float pixY = sc<float>(y) + 0.5F;
        for (int x = 0; x <= outTileSize; ++x) {
            const int     mx    = outTexSize - 1 - x;
            const float   pixX  = sc<float>(x) + 0.5F;
            const float   alpha = evaluateShadowNinePatchAlpha(pixX, pixY, fullS, fullS, range, radius, roundingPower, key.shadowPower, key.hasCutout, cutoutInset, cutoutRadius);
            const uint8_t byte  = sc<uint8_t>(std::clamp(std::lround(alpha * 255.0F), 0L, 255L));

            pixels[sc<size_t>(y) * outTexSize + x]   = byte;
            pixels[sc<size_t>(y) * outTexSize + mx]  = byte;
            pixels[sc<size_t>(my) * outTexSize + x]  = byte;
            pixels[sc<size_t>(my) * outTexSize + mx] = byte;
        }
    }

    return pixels;
}

size_t Render::GL::buildShadowNinePatchQuads(float boxW, float boxH, int tileSize, int texSize, bool includeCenter, std::array<SShadowNinePatchVertex, 54>& outVerts) {
    if (boxW <= 0.0F || boxH <= 0.0F || tileSize <= 0 || texSize <= 0)
        return 0;

    const float T       = sc<float>(tileSize);
    const float invW    = 1.0F / boxW;
    const float invH    = 1.0F / boxH;
    const float invS    = 1.0F / sc<float>(texSize);
    const float uLeft1  = T * invS;
    const float uMid    = (T + 0.5F) * invS;
    const float uRight0 = (T + 1.0F) * invS;
    const float vTop1   = T * invS;
    const float vMid    = (T + 0.5F) * invS;
    const float vBot0   = (T + 1.0F) * invS;

    size_t      n = 0;
    auto        emitQuad = [&](float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1) {
        if (x1 <= x0 || y1 <= y0)
            return;
        const float nx0 = x0 * invW;
        const float ny0 = y0 * invH;
        const float nx1 = x1 * invW;
        const float ny1 = y1 * invH;
        outVerts[n++]   = {nx0, ny0, u0, v0};
        outVerts[n++]   = {nx0, ny1, u0, v1};
        outVerts[n++]   = {nx1, ny0, u1, v0};
        outVerts[n++]   = {nx1, ny0, u1, v0};
        outVerts[n++]   = {nx0, ny1, u0, v1};
        outVerts[n++]   = {nx1, ny1, u1, v1};
    };

    // 4 corners
    emitQuad(0.0F, 0.0F, T, T, 0.0F, 0.0F, uLeft1, vTop1);
    emitQuad(boxW - T, 0.0F, boxW, T, uRight0, 0.0F, 1.0F, vTop1);
    emitQuad(0.0F, boxH - T, T, boxH, 0.0F, vBot0, uLeft1, 1.0F);
    emitQuad(boxW - T, boxH - T, boxW, boxH, uRight0, vBot0, 1.0F, 1.0F);

    // 4 perimeter edges
    emitQuad(T, 0.0F, boxW - T, T, uMid, 0.0F, uMid, vTop1);
    emitQuad(T, boxH - T, boxW - T, boxH, uMid, vBot0, uMid, 1.0F);
    emitQuad(0.0F, T, T, boxH - T, 0.0F, vMid, uLeft1, vMid);
    emitQuad(boxW - T, T, boxW, boxH - T, uRight0, vMid, 1.0F, vMid);

    if (includeCenter)
        emitQuad(T, T, boxW - T, boxH - T, uMid, vMid, uMid, vMid);

    return n;
}

bool CShadowNinePatchCache::ensureShaders() {
    if (!m_shaderLinear) {
        auto sh = makeShared<CShader>();
        if (!sh->createProgram(NINE_PATCH_VERT, NINE_PATCH_FRAG_LINEAR, true, true))
            return false;
        m_shaderLinear = std::move(sh);
    }
    if (!m_shaderSRGB) {
        auto sh = makeShared<CShader>();
        if (!sh->createProgram(NINE_PATCH_VERT, NINE_PATCH_FRAG_SRGB, true, true))
            return false;
        m_shaderSRGB = std::move(sh);
    }
    return true;
}

CShadowNinePatchCache::SEntry* CShadowNinePatchCache::getOrCreate(CHyprOpenGLImpl& gl, const SShadowNinePatchKey& key) {
    for (auto it = m_entries.begin(); it != m_entries.end(); ++it) {
        if (it->key == key) {
            if (it != m_entries.begin())
                m_entries.splice(m_entries.begin(), m_entries, it);
            return &m_entries.front();
        }
    }

    int                  tileSize = 0;
    int                  texSize  = 0;
    std::vector<uint8_t> pixels   = rasterizeShadowNinePatch(key, tileSize, texSize);
    if (tileSize <= 0 || tileSize > MAX_TILE_SIZE || texSize <= 0)
        return nullptr;

    while (m_entries.size() >= MAX_ENTRIES) {
        const GLuint oldTex = m_entries.back().tex;
        if (oldTex != 0) {
            gl.onTextureDeleted(oldTex);
            glDeleteTextures(1, &oldTex);
        }
        m_entries.pop_back();
    }

    GLuint tex = 0;
    glGenTextures(1, &tex);
    if (tex == 0)
        return nullptr;

    gl.setActiveTexture(GL_TEXTURE0);
    gl.bindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_R8, texSize, texSize);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, texSize, texSize, GL_RED, GL_UNSIGNED_BYTE, pixels.data());
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);

    m_entries.push_front(SEntry{
        .key      = key,
        .tex      = tex,
        .tileSize = tileSize,
        .texSize  = texSize,
    });
    return &m_entries.front();
}

bool CShadowNinePatchCache::draw(CHyprOpenGLImpl& gl, CRenderContext& ctx, const CBox& newBox, const std::array<GLfloat, 9>& glMatrix, const CRegion& drawRegion,
                                 const SShadowNinePatchKey& key, const CHyprColor& convertedColor, float finalAlpha, bool srgbPremultiply) {
    if (!ensureShaders())
        return false;

    SEntry* entry = getOrCreate(gl, key);
    if (!entry)
        return false;

    const float boxW = sc<float>(newBox.width);
    const float boxH = sc<float>(newBox.height);
    if (boxW < sc<float>(2 * entry->tileSize) || boxH < sc<float>(2 * entry->tileSize))
        return false;

    std::array<SShadowNinePatchVertex, 54> verts;
    const size_t                           vertCount = buildShadowNinePatchQuads(boxW, boxH, entry->tileSize, entry->texSize, !key.hasCutout, verts);
    if (vertCount == 0)
        return false;

    WP<CShader> shader = gl.useShader(srgbPremultiply ? m_shaderSRGB : m_shaderLinear);
    shader->setUniformMatrix3fv(SHADER_PROJ, 1, GL_TRUE, glMatrix);
    shader->setUniformInt(SHADER_TEX, 0);

    if (srgbPremultiply) {
        shader->setUniformFloat4(SHADER_COLOR, toLinearSRGB(sc<float>(convertedColor.r)), toLinearSRGB(sc<float>(convertedColor.g)),
                                 toLinearSRGB(sc<float>(convertedColor.b)), finalAlpha);
    } else {
        shader->setUniformFloat4(SHADER_COLOR, sc<float>(convertedColor.r), sc<float>(convertedColor.g), sc<float>(convertedColor.b), finalAlpha);
    }

    gl.setActiveTexture(GL_TEXTURE0);
    gl.bindTexture(GL_TEXTURE_2D, entry->tex);

    gl.bindVertexArray(gl.sharedUvVao());
    gl.bindArrayBuffer(gl.sharedUvVbo());
    glBufferData(GL_ARRAY_BUFFER, sc<GLsizeiptr>(vertCount * sizeof(SShadowNinePatchVertex)), verts.data(), GL_STREAM_DRAW);

    gl.drawArraysWithDamage(ctx, drawRegion, ctx.m_data.transformDamage, GL_TRIANGLES, sc<GLsizei>(vertCount));
    return true;
}

void CShadowNinePatchCache::clear(CHyprOpenGLImpl* gl) {
    for (const auto& entry : m_entries) {
        if (entry.tex != 0) {
            if (gl)
                gl->onTextureDeleted(entry.tex);
            glDeleteTextures(1, &entry.tex);
        }
    }
    m_entries.clear();
    if (m_shaderLinear) {
        m_shaderLinear->destroy();
        m_shaderLinear.reset();
    }
    if (m_shaderSRGB) {
        m_shaderSRGB->destroy();
        m_shaderSRGB.reset();
    }
}
