#pragma once

#include "../../../../helpers/math/Math.hpp"

#include <cstddef>
#include <optional>
#include <string>

namespace Layout::Floating::Detail {
    constexpr size_t        REMEMBERED_SIZE_CACHE_CAPACITY = 256;

    std::optional<Vector2D> readRememberedSize(const std::string& app);
    void                    recordRememberedSize(const std::string& app, const Vector2D& size);
    void                    flushRememberedSizes();
    void                    clearRememberedSizeCache();
    size_t                  rememberedSizeCacheSize();
}
