#include <desktop/DockOcclusion.hpp>
#include <Compositor.hpp>
#include <ipc/s1/S1.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <format>
#include <limits>
#include <memory>

TEST(Desktop, dockRectOccluded) {
    // 1920x1080 logical monitor at (0, 0), centered dock 600x72 at bottom -> y in [1008, 1080], x in [660, 1260]
    const Desktop::SDockRect dock{.x = 660.0, .w = 600.0, .h = 72.0};

    // Tiled window on active workspace always occludes
    EXPECT_TRUE(Desktop::dockRectOccluded(0, 0, 1920, 1080, dock, {.mapped = true, .floating = false, .x = 0, .y = 0, .w = 500, .h = 500}));

    // Fullscreen floating window always occludes
    EXPECT_TRUE(Desktop::dockRectOccluded(0, 0, 1920, 1080, dock, {.mapped = true, .floating = true, .fullscreen = true, .x = 0, .y = 0, .w = 500, .h = 500}));

    // Floating window clear above dock
    EXPECT_FALSE(Desktop::dockRectOccluded(0, 0, 1920, 1080, dock, {.mapped = true, .floating = true, .x = 700, .y = 200, .w = 500, .h = 808}));

    // Floating window overlapping dock by 1px vertically
    EXPECT_TRUE(Desktop::dockRectOccluded(0, 0, 1920, 1080, dock, {.mapped = true, .floating = true, .x = 700, .y = 200, .w = 500, .h = 809}));

    // Floating window at bottom but horizontally to the left of centered dock
    EXPECT_FALSE(Desktop::dockRectOccluded(0, 0, 1920, 1080, dock, {.mapped = true, .floating = true, .x = 100, .y = 800, .w = 560, .h = 280}));

    // Floating window at bottom overlapping centered dock horizontally
    EXPECT_TRUE(Desktop::dockRectOccluded(0, 0, 1920, 1080, dock, {.mapped = true, .floating = true, .x = 100, .y = 800, .w = 561, .h = 280}));

    // Hidden / minimized / unmapped windows never occlude
    EXPECT_FALSE(Desktop::dockRectOccluded(0, 0, 1920, 1080, dock, {.mapped = true, .minimized = true, .floating = false}));
    EXPECT_FALSE(Desktop::dockRectOccluded(0, 0, 1920, 1080, dock, {.mapped = true, .hidden = true, .floating = false}));
    EXPECT_FALSE(Desktop::dockRectOccluded(0, 0, 1920, 1080, dock, {.mapped = false, .floating = false}));

    // Offset secondary monitor (1920, 0)
    EXPECT_FALSE(Desktop::dockRectOccluded(1920, 0, 1920, 1080, dock, {.mapped = true, .floating = true, .x = 700, .y = 900, .w = 500, .h = 180}));
    EXPECT_TRUE(Desktop::dockRectOccluded(1920, 0, 1920, 1080, dock, {.mapped = true, .floating = true, .x = 2620, .y = 900, .w = 500, .h = 180}));

    // Non-finite or negative dock extents never occlude
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    EXPECT_FALSE(Desktop::dockRectOccluded(0, 0, 1920, 1080, {.x = nan, .w = 600.0, .h = 72.0}, {.mapped = true, .floating = false}));
    EXPECT_FALSE(Desktop::dockRectOccluded(0, 0, 1920, 1080, {.x = 0.0, .w = inf, .h = 72.0}, {.mapped = true, .floating = false}));
    EXPECT_FALSE(Desktop::dockRectOccluded(0, 0, 1920, 1080, {.x = 0.0, .w = -10.0, .h = 72.0}, {.mapped = true, .floating = false}));
    EXPECT_FALSE(Desktop::dockRectOccluded(0, 0, 1920, 1080, {.x = 0.0, .w = 600.0, .h = inf}, {.mapped = true, .floating = false}));
}

TEST(Desktop, dockOcclusionRejectsNonFiniteAndCapsEntries) {
    Desktop::CDockOcclusion occ;
    const double            nan = std::numeric_limits<double>::quiet_NaN();
    const double            inf = std::numeric_limits<double>::infinity();

    EXPECT_FALSE(occ.setRect("", 0.0, 100.0, 50.0));
    EXPECT_FALSE(occ.setRect("DP-1", nan, 100.0, 50.0));
    EXPECT_FALSE(occ.setRect("DP-1", 0.0, inf, 50.0));
    EXPECT_FALSE(occ.setRect("DP-1", 0.0, 100.0, inf));
    EXPECT_FALSE(occ.setRect("DP-1", 0.0, -1.0, 50.0));
    EXPECT_FALSE(occ.setRect("DP-1", 0.0, 100.0, 0.0));
    EXPECT_FALSE(occ.setRect("DP-1", 2e6, 100.0, 50.0));

    // Fill to max 16 distinct monitor entries; 17th must be rejected.
    for (int i = 0; i < 16; ++i)
        occ.setRect(std::format("MON-{}", i), 0.0, 500.0, 64.0);

    // Updating an existing entry stays valid, clearing frees a slot.
    occ.setRect("MON-0", 10.0, 400.0, 64.0);
    occ.clearRect("MON-0");
    occ.setRect("MON-16", 0.0, 500.0, 64.0);

    // Verify IPC lerpdockrect validation rejects NaN/Inf/out-of-bounds inputs.
    std::unique_ptr<wl_display, decltype(&wl_display_destroy)> display{wl_display_create(), &wl_display_destroy};
    ASSERT_NE(display, nullptr);
    auto prevComp = std::move(Core::compositor());
    auto tmpDir   = std::filesystem::temp_directory_path() / std::format("hyprlerp-dockipc-{}", std::chrono::steady_clock::now().time_since_epoch().count());
    std::filesystem::create_directories(tmpDir);

    Core::compositor()                 = makeUnique<Core::CCompositor>(true);
    Core::compositor()->m_wlDisplay    = display.get();
    Core::compositor()->m_wlEventLoop  = wl_display_get_event_loop(display.get());
    Core::compositor()->m_instancePath = tmpDir.string();

    IPC::Socket1::CSocket1 sock1;
    EXPECT_EQ(sock1.invoke("lerpdockrect DP-1 nan 600 72"), "invalid");
    EXPECT_EQ(sock1.invoke("lerpdockrect DP-1 0 inf 72"), "invalid");
    EXPECT_EQ(sock1.invoke("lerpdockrect DP-1 0 600 inf"), "invalid");
    EXPECT_EQ(sock1.invoke("lerpdockrect DP-1 0 -10 72"), "invalid");
    EXPECT_EQ(sock1.invoke("lerpdockrect DP-1 10abc 600 72"), "invalid");
    EXPECT_EQ(sock1.invoke("lerpdockrect DP-1 0 600 72"), "ok:0");
    EXPECT_EQ(sock1.invoke("lerpdockrect DP-1 clear"), "ok");

    Core::compositor().reset();
    Core::compositor() = std::move(prevComp);
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
}
