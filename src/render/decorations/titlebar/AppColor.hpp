#pragma once

#include "../../../desktop/DesktopTypes.hpp"
#include "../../../helpers/Color.hpp"

#include <hyprutils/math/Box.hpp>
#include <hyprutils/math/Region.hpp>
#include <hyprutils/math/Vector2D.hpp>

#include <wayland-server-protocol.h>

#include <cstddef>
#include <optional>

class CWLSurfaceResource;
struct SSurfaceState;

namespace TitleBarDecor::AppColor {
    inline constexpr size_t MAX_SAMPLE_WIDTH = 4096;

    struct SSampleSpan {
        double x0    = 0.0;
        double y     = 0.0;
        double step  = 1.0;
        size_t count = 0;
    };

    std::optional<SSampleSpan> computeSampleSpan(const Hyprutils::Math::Vector2D& rootSize, const std::optional<Hyprutils::Math::CBox>& clientGeometry = std::nullopt);
    bool damageTouchesSampleSpan(const SSampleSpan& span, const Hyprutils::Math::Vector2D& surfaceOffset, const Hyprutils::Math::Vector2D& surfaceSize,
                                 const Hyprutils::Math::CRegion& surfaceDamage, const Hyprutils::Math::CRegion& bufferDamage, const Hyprutils::Math::CBox& bufferSource,
                                 int bufferScale, wl_output_transform transform);
    bool commitTouchesTop(PHLWINDOW window, const SP<CWLSurfaceResource>& surface, const Hyprutils::Math::Vector2D& offset, const SSurfaceState& pending);

    enum class eSampleStatus : uint8_t {
        READY = 0,
        PENDING,
    };

    struct SSampleResult {
        eSampleStatus             status = eSampleStatus::READY;
        std::optional<CHyprColor> color;
    };

    // Non-blocking PBO-backed top-edge sampling: kicks an async glReadPixels + GLsync fence
    // on frame N and maps the completed PBO with zero GPU pipeline stall on frame N+1.
    SSampleResult sampleAsync(PHLWINDOW window);
    void          cleanup();
}
