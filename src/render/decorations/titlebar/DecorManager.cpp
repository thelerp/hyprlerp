#include "DecorManager.hpp"
#include "AppColor.hpp"
#include "DecorStyle.hpp"
#include "DockTargets.hpp"
#include "TitleBar.hpp"
#include "WindowMotion.hpp"
#include "WorkspaceMode.hpp"

#include "../../../config/shared/actions/ConfigActions.hpp"
#include "../../../desktop/state/FocusState.hpp"
#include "../../../desktop/state/WindowState.hpp"
#include "../../../desktop/view/window/Window.hpp"
#include "../../../desktop/view/window/WindowPresentation.hpp"
#include "../../../event/EventBus.hpp"
#include "../../../layout/LayoutManager.hpp"
#include "../../../managers/SessionLockManager.hpp"
#include "../../../managers/eventLoop/EventLoopManager.hpp"
#include "../../../managers/fullscreen/FullscreenController.hpp"
#include "../../../output/Monitor.hpp"
#include "../../Renderer.hpp"

#include <cctype>
#include <charconv>
#include <cstdint>
#include <functional>
#include <ranges>
#include <string_view>

namespace TitleBarDecor {
    namespace {
        UP<SState> g_state;
        bool       g_initialized = false;

        // Persisted across early Lua config evaluation before TitleBarDecor::init() runs.
        std::vector<std::string> g_earlyHiddenFor;
        std::vector<std::string> g_earlyForcedFor;

        void forEachBar(const std::function<void(CTitleBar*)>& fn) {
            if (!g_state)
                return;
            for (const auto& ref : g_state->decorated)
                if (const auto W = ref.lock(); W && W->mapped())
                    if (const auto BAR = CTitleBar::of(W))
                        fn(BAR);
        }

        void onOpen(PHLWINDOW window) {
            if (!g_state || !window)
                return;
            if (CTitleBar::of(window) || !CTitleBar::wanted(window) || CTitleBar::hiddenFor(window) || !Style::bars())
                return;
            auto       bar = makeShared<CTitleBar>(window);
            const auto BAR = bar.get();
            window->presentation().addDecoration(std::move(bar));
            std::erase_if(g_state->decorated, [](const auto& w) { return w.expired(); });
            g_state->decorated.emplace_back(window);
            BAR->keepOnScreen();
            BAR->animate();
        }

        void decorateOpen() {
            if (!g_state || !Desktop::windowState())
                return;
            for (const auto& w : Desktop::windowState()->windows())
                if (w && w->mapped() && !w->isHidden())
                    onOpen(w);
        }

        void removeAllBars() {
            if (!g_state)
                return;
            for (const auto& ref : g_state->decorated)
                if (const auto W = ref.lock())
                    if (const auto BAR = CTitleBar::of(W))
                        W->presentation().removeDecoration(BAR);
            g_state->decorated.clear();
        }

        void applyBars() {
            if (!Style::bars()) {
                removeAllBars();
                return;
            }
            decorateOpen();
        }

        void applyHidden() {
            if (!g_state)
                return;
            for (const auto& ref : g_state->decorated) {
                const auto W = ref.lock();
                if (W && (CTitleBar::hiddenFor(W) || !CTitleBar::wanted(W)))
                    if (const auto BAR = CTitleBar::of(W))
                        W->presentation().removeDecoration(BAR);
            }
            std::erase_if(g_state->decorated, [](const auto& ref) {
                const auto W = ref.lock();
                return !W || !CTitleBar::of(W);
            });
            if (Style::bars())
                decorateOpen();
        }

        void detachBar(PHLWINDOW window) {
            if (!g_state || !window)
                return;
            if (g_state->hovered.lock() == window)
                g_state->hover(nullptr, false);
            if (g_state->revealed.lock() == window)
                g_state->reveal(nullptr);
            if (g_state->waiting.lock() == window)
                g_state->waiting.reset();
            if (g_state->dragging.lock() == window)
                g_state->dragging.reset();
            if (const auto BAR = CTitleBar::of(window)) {
                window->presentation().removeDecoration(BAR);
                if (g_pHyprRenderer && window->mapped())
                    g_pHyprRenderer->damageWindow(window);
            }
            std::erase_if(g_state->decorated, [&window](const auto& ref) {
                const auto W = ref.lock();
                return !W || W == window;
            });
        }

        void syncBar(PHLWINDOW window) {
            if (!g_state || !window)
                return;
            const bool want = window->mapped() && !window->isHidden() && Style::bars() && CTitleBar::wanted(window) && !CTitleBar::hiddenFor(window);
            const auto BAR  = CTitleBar::of(window);
            if (want && !BAR) {
                onOpen(window);
            } else if (!want && BAR) {
                detachBar(window);
            } else if (want && BAR) {
                BAR->reposition();
                BAR->animate();
            }
        }

        void parseAppList(lua_State* L, std::vector<std::string>& out) {
            const std::string ids = luaL_optstring(L, 1, "");
            out.clear();
            for (const auto ID : std::views::split(ids, ',')) {
                std::string_view sv{ID};
                while (!sv.empty() && std::isspace(sc<unsigned char>(sv.front())))
                    sv.remove_prefix(1);
                while (!sv.empty() && std::isspace(sc<unsigned char>(sv.back())))
                    sv.remove_suffix(1);
                if (!sv.empty())
                    out.emplace_back(sv);
            }
        }

        void paintOverFullscreen(const Event::SRenderStageEvent& event) {
            if (!g_state || event.stage != RENDER_LAST_MOMENT || !event.monitor || !event.context || CSessionLockManager::locked())
                return;
            for (const auto& ref : g_state->decorated) {
                const auto W   = ref.lock();
                const auto BAR = W ? CTitleBar::of(W) : nullptr;
                if (BAR && (!g_pWindowMotion || !g_pWindowMotion->suppressed(W)) && BAR->overFullscreen(event.monitor))
                    BAR->paint(event.context->get(), event.monitor, 1.F, W->presentation().renderPresentation());
            }
        }

        void animateWindow(PHLWINDOW window) {
            if (const auto BAR = window ? CTitleBar::of(window) : nullptr)
                BAR->animate();
        }

        PHLWINDOW windowFromArg(lua_State* L) {
            const char* id = lua_type(L, 1) == LUA_TSTRING ? lua_tostring(L, 1) : nullptr;
            if (!id || !*id)
                return Desktop::focusState()->window();
            std::string_view text{id};
            if (text.starts_with("0x"))
                text.remove_prefix(2);
            std::uintptr_t address  = 0;
            const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), address, 16);
            if (error != std::errc{} || end != text.data() + text.size())
                return Desktop::focusState()->window();
            for (const auto& candidate : Desktop::windowState()->windows())
                if (reinterpret_cast<std::uintptr_t>(candidate.get()) == address)
                    return candidate;
            return nullptr;
        }
    }

    SState& state() {
        if (!g_state)
            g_state = makeUnique<SState>();
        return *g_state;
    }

    bool hasState() {
        return g_state != nullptr;
    }

    void init() {
        if (g_initialized)
            return;

        g_state            = makeUnique<SState>();
        g_state->hiddenFor = g_earlyHiddenFor;
        g_state->forcedFor = g_earlyForcedFor;

        Style::init();
        WorkspaceMode::init();
        Pointer::init();
        g_pWindowMotion = makeUnique<CWindowMotion>();

        g_state->resample = makeShared<CEventLoopTimer>(
            std::nullopt,
            [](SP<CEventLoopTimer>, void*) {
                if (g_state)
                    g_state->resampleDeadline.reset();
                forEachBar([](CTitleBar* bar) { bar->retry(); });
            },
            nullptr);
        if (g_pEventLoopManager)
            g_pEventLoopManager->addTimer(g_state->resample);

        auto& events       = Event::bus()->m_events;
        g_state->listeners = {
            events.window.open.listen([](PHLWINDOW w) {
                WorkspaceMode::onOpen(w);
                onOpen(w);
            }),
            events.window.title.listen([](PHLWINDOW w) {
                if (const auto BAR = w ? CTitleBar::of(w) : nullptr)
                    BAR->damageEntire();
            }),
            // Never call alterZOrder() here: its synthetic pointer move recurses into title-bar drags.
            events.window.active.listen([](PHLWINDOW w, Desktop::eFocusReason reason) {
                if (w &&
                    ((static_cast<uint32_t>(reason) & static_cast<uint32_t>(Desktop::FOCUS_REASON_CLICK)) || reason == Desktop::FOCUS_REASON_DISPATCH_FOCUSWINDOW ||
                     reason == Desktop::FOCUS_REASON_KEYBIND || reason == Desktop::FOCUS_REASON_SWITCH_TO_WINDOW_HARD))
                    Desktop::windowState()->raise(w);
                animateWindow(g_state->active.lock());
                animateWindow(w);
                g_state->active = w;
            }),
            events.window.floating.listen([](PHLWINDOW w) {
                if (g_layoutManager->dragController()->target() != w->layoutTarget() && Fullscreen::controller()->isFullscreen(w))
                    Fullscreen::controller()->setFullscreenMode(w, Fullscreen::FSMODE_NONE, Fullscreen::FSMODE_NONE);
                Pointer::modeChanged(w, true);
            }),
            events.window.moveToWorkspace.listen([](PHLWINDOW w, PHLWORKSPACE workspace) { WorkspaceMode::onMove(w, workspace); }),
            events.window.fullscreen.listen([](PHLWINDOW w) {
                WorkspaceMode::onFullscreen(w);
                Pointer::modeChanged(w, false);
            }),
            events.window.updateRules.listen([](PHLWINDOW w) { syncBar(w); }),
            events.config.reloaded.listen([] {
                Style::reloaded();
                g_state->clearGlyphCache();
                applyBars();
                forEachBar([](CTitleBar* bar) {
                    bar->resample();
                    bar->reposition();
                    bar->animate();
                    bar->damageEntire();
                });
            }),
            events.config.props_refreshed.listen([](bool) {
                Style::restyle();
                applyBars();
                forEachBar([](CTitleBar* bar) {
                    bar->reposition();
                    bar->animate();
                    bar->damageEntire();
                });
            }),
            // Reset per-frame AppColor glReadPixels budget and disable direct scanout while a title bar is shown over fullscreen.
            events.render.preChecks.listen([](PHLMONITOR m) {
                g_state->sampledThisFrame = false;
                forEachBar([&](CTitleBar* bar) {
                    if (bar->overFullscreen(m))
                        m->m_solitaryClient.reset();
                });
            }),
            events.render.stage.listen(paintOverFullscreen),
            events.input.mouse.move.listen([](Vector2D pos, Event::SCallbackInfo& info) { Pointer::move(pos, info); }),
            events.input.mouse.button.listen([](IPointer::SButtonEvent e, Event::SCallbackInfo& info) { Pointer::button(e, info); }),
        };
        if (g_pSessionLockManager)
            g_state->listeners.emplace_back(g_pSessionLockManager->m_events.lock.listen([] { Pointer::resetOnLock(); }));

        g_initialized = true;
        decorateOpen();
        WorkspaceMode::applyAll();
    }

    void exit() {
        if (!g_initialized)
            return;

        g_initialized = false;
        WorkspaceMode::exit();
        g_pWindowMotion.reset();
        if (g_state) {
            g_state->listeners.clear();
            Pointer::exit();
            if (g_state->resample && g_pEventLoopManager)
                g_pEventLoopManager->removeTimer(g_state->resample);
            g_state->resample.reset();
            g_state->clearGlyphCache();
            AppColor::cleanup();
            removeAllBars();
            g_state.reset();
        }
        Style::exit();
    }

    int luaHiddenFor(lua_State* L) {
        parseAppList(L, g_earlyHiddenFor);
        if (g_state) {
            g_state->hiddenFor = g_earlyHiddenFor;
            if (g_initialized)
                applyHidden();
        }
        return 0;
    }

    int luaForcedFor(lua_State* L) {
        parseAppList(L, g_earlyForcedFor);
        if (g_state) {
            g_state->forcedFor = g_earlyForcedFor;
            if (g_initialized)
                applyHidden();
        }
        return 0;
    }

    int luaRestyle(lua_State*) {
        if (!g_initialized || !g_state)
            return 0;
        Style::restyle();
        g_state->clearGlyphCache();
        applyBars();
        forEachBar([](CTitleBar* bar) {
            bar->resample();
            bar->reposition();
            bar->animate();
            bar->damageEntire();
        });
        return 0;
    }

    int luaToggleMaximize(lua_State* L) {
        if (const auto w = windowFromArg(L))
            (void)Config::Actions::fullscreenWindow(Fullscreen::FSMODE_MAXIMIZED, true, w);
        return 0;
    }

    int luaToggleWorkspaceMode(lua_State*) {
        WorkspaceMode::toggle();
        return 0;
    }

    int luaDockTargets(lua_State* L) {
        return DockTargets::publishLua(L);
    }

    void SState::scheduleResample(std::chrono::steady_clock::time_point now, std::chrono::milliseconds delay) {
        if (!resample)
            return;
        delay               = std::max(delay, std::chrono::milliseconds(1));
        const auto deadline = now + delay;
        if (!resample->armed() || !resampleDeadline || deadline < *resampleDeadline) {
            resampleDeadline = deadline;
            resample->updateTimeout(std::chrono::duration_cast<Time::steady_dur>(delay));
        }
    }
}
