#include <algorithm>
#include <cstdlib>
#include <fcntl.h>
#include <format>
#include <print>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

#include <wayland-client.h>
#include <wayland.hpp>
#include <wlr-foreign-toplevel-management-unstable-v1.hpp>
#include <xdg-shell.hpp>

#include <hyprutils/memory/Casts.hpp>
#include <hyprutils/memory/SharedPtr.hpp>

using namespace Hyprutils::Memory;

struct SHandle {
    CSharedPointer<CCZwlrForeignToplevelHandleV1> resource;
    std::string                                   appID;
};

struct SState {
    wl_display*                                    display = nullptr;
    CSharedPointer<CCWlRegistry>                   registry;
    CSharedPointer<CCZwlrForeignToplevelManagerV1> manager;
    std::vector<CSharedPointer<SHandle>>           handles;
    CSharedPointer<CCZwlrForeignToplevelHandleV1>  target;
    std::string                                    targetAppID;

    // minimize-to: a toplevel of its own (app id "lerp-dock") whose surface the rectangle is given relative to
    CSharedPointer<CCWlCompositor> compositor;
    CSharedPointer<CCWlShm>        shm;
    CSharedPointer<CCXdgWmBase>    xdgWm;
    CSharedPointer<CCWlSurface>    dockSurface;
    CSharedPointer<CCXdgSurface>   dockXdgSurface;
    CSharedPointer<CCXdgToplevel>  dockToplevel;
    CSharedPointer<CCWlShmPool>    pool;
    CSharedPointer<CCWlBuffer>     buffer;
    bool                           dockMapped = false;
};

static void disconnect(SState& state) {
    auto* display = state.display;
    state         = {};
    if (display)
        wl_display_disconnect(display);
}

static bool bindManager(SState& state) {
    state.registry = makeShared<CCWlRegistry>(rc<wl_proxy*>(wl_display_get_registry(state.display)));
    state.registry->setGlobal([&state](CCWlRegistry* registry, uint32_t name, const char* interface, uint32_t version) {
        const std::string_view IFACE = interface;
        if (IFACE == "wl_compositor")
            state.compositor = makeShared<CCWlCompositor>(rc<wl_proxy*>(wl_registry_bind(rc<wl_registry*>(registry->resource()), name, &wl_compositor_interface, 4)));
        else if (IFACE == "wl_shm")
            state.shm = makeShared<CCWlShm>(rc<wl_proxy*>(wl_registry_bind(rc<wl_registry*>(registry->resource()), name, &wl_shm_interface, 1)));
        else if (IFACE == "xdg_wm_base")
            state.xdgWm = makeShared<CCXdgWmBase>(rc<wl_proxy*>(wl_registry_bind(rc<wl_registry*>(registry->resource()), name, &xdg_wm_base_interface, 1)));

        if (IFACE != "zwlr_foreign_toplevel_manager_v1")
            return;

        state.manager = makeShared<CCZwlrForeignToplevelManagerV1>(
            rc<wl_proxy*>(wl_registry_bind(rc<wl_registry*>(registry->resource()), name, &zwlr_foreign_toplevel_manager_v1_interface, std::min(version, 3U))));
        state.manager->setToplevel([&state](CCZwlrForeignToplevelManagerV1*, wl_proxy* resource) {
            const auto HANDLE = makeShared<SHandle>();
            HANDLE->resource  = makeShared<CCZwlrForeignToplevelHandleV1>(resource);
            auto* handle      = HANDLE.get();

            HANDLE->resource->setAppId([handle](CCZwlrForeignToplevelHandleV1*, const char* appID) { handle->appID = appID; });
            HANDLE->resource->setDone([&state, handle](CCZwlrForeignToplevelHandleV1*) {
                if (handle->appID == state.targetAppID)
                    state.target = handle->resource;
            });
            HANDLE->resource->setClosed([&state, handle](CCZwlrForeignToplevelHandleV1*) {
                if (state.target == handle->resource)
                    state.target.reset();
            });
            state.handles.emplace_back(HANDLE);
        });
        state.manager->setFinished([](CCZwlrForeignToplevelManagerV1*) {});
    });
    state.registry->setGlobalRemove([](CCWlRegistry*, uint32_t) {});

    if (wl_display_roundtrip(state.display) < 0)
        return false;

    return !!state.manager;
}

static bool findTarget(SState& state) {
    for (size_t i = 0; i < 3 && !state.target; ++i) {
        if (wl_display_roundtrip(state.display) < 0)
            return false;
    }

    return !!state.target;
}

// Map a small toplevel with the app id "lerp-dock"; set_rectangle is given relative to its surface.
static bool mapDock(SState& state) {
    if (!state.compositor || !state.shm || !state.xdgWm)
        return false;

    state.xdgWm->setPing([&state](CCXdgWmBase*, uint32_t serial) { state.xdgWm->sendPong(serial); });
    state.dockSurface    = makeShared<CCWlSurface>(state.compositor->sendCreateSurface());
    state.dockXdgSurface = makeShared<CCXdgSurface>(state.xdgWm->sendGetXdgSurface(state.dockSurface->resource()));
    state.dockToplevel   = makeShared<CCXdgToplevel>(state.dockXdgSurface->sendGetToplevel());

    constexpr int W    = 200;
    constexpr int H    = 100;
    const auto    NAME = std::format("/wl-shm-wlr-foreign-toplevel-{}", getpid());
    const int     FD   = shm_open(NAME.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
    if (FD < 0 || shm_unlink(NAME.c_str()) < 0 || ftruncate(FD, W * H * 4) < 0)
        return false;
    state.pool   = makeShared<CCWlShmPool>(state.shm->sendCreatePool(FD, W * H * 4));
    state.buffer = makeShared<CCWlBuffer>(state.pool->sendCreateBuffer(0, W, H, W * 4, WL_SHM_FORMAT_XRGB8888));
    close(FD);

    state.dockXdgSurface->setConfigure([&state](CCXdgSurface*, uint32_t serial) {
        state.dockXdgSurface->sendAckConfigure(serial);
        state.dockSurface->sendAttach(state.buffer.get(), 0, 0);
        state.dockSurface->sendCommit();
        state.dockMapped = true;
    });
    state.dockToplevel->sendSetAppId("lerp-dock");
    state.dockSurface->sendAttach(nullptr, 0, 0);
    state.dockSurface->sendCommit();

    for (int i = 0; i < 5 && !state.dockMapped; ++i) {
        if (wl_display_roundtrip(state.display) < 0)
            return false;
    }
    // let the compositor place the dock at its final size before anything refers to its position
    usleep(400 * 1000);
    return state.dockMapped && wl_display_roundtrip(state.display) >= 0;
}

int main(int argc, char** argv) {
    if (argc != 3 && argc != 7) {
        std::println(stderr, "usage: wlr-foreign-toplevel APP_ID minimize|restore|maximize|unmaximize | APP_ID minimize-to X Y W H");
        return 1;
    }

    const std::string_view ACTION = argv[2];
    if (ACTION != "minimize" && ACTION != "restore" && ACTION != "maximize" && ACTION != "unmaximize" && !(ACTION == "minimize-to" && argc == 7)) {
        std::println(stderr, "unknown action: {}", ACTION);
        return 1;
    }

    SState state{
        .targetAppID = argv[1],
    };
    state.display = wl_display_connect(nullptr);
    if (!state.display) {
        std::println(stderr, "failed to connect to Wayland display");
        return 1;
    }

    if (!bindManager(state)) {
        std::println(stderr, "foreign toplevel manager is unavailable");
        disconnect(state);
        return 1;
    }

    if (!findTarget(state)) {
        std::println(stderr, "no foreign toplevel found for app ID {}", state.targetAppID);
        disconnect(state);
        return 1;
    }

    if (ACTION == "minimize-to") {
        if (!mapDock(state)) {
            std::println(stderr, "failed to map the dock toplevel");
            disconnect(state);
            return 1;
        }
        state.target->sendSetRectangle(state.dockSurface->resource(), std::atoi(argv[3]), std::atoi(argv[4]), std::atoi(argv[5]), std::atoi(argv[6]));
    }

    if (ACTION == "minimize" || ACTION == "minimize-to")
        state.target->sendSetMinimized();
    else if (ACTION == "restore")
        state.target->sendUnsetMinimized();
    else if (ACTION == "maximize")
        state.target->sendSetMaximized();
    else
        state.target->sendUnsetMaximized();

    bool ROUNDTRIP_OK = wl_display_roundtrip(state.display) >= 0;

    // the dock stays up while the test looks at the minimize animation: the rectangle is relative to its surface
    if (ACTION == "minimize-to") {
        for (int i = 0; i < 15 && ROUNDTRIP_OK; ++i) {
            usleep(100 * 1000);
            ROUNDTRIP_OK = wl_display_roundtrip(state.display) >= 0;
        }
    }
    disconnect(state);

    if (!ROUNDTRIP_OK) {
        std::println(stderr, "failed to synchronize {} request", ACTION);
        return 1;
    }

    return 0;
}
