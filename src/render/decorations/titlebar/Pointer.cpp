#include "TitleBar.hpp"
#include "DecorStyle.hpp"

#include "../../../config/shared/actions/ConfigActions.hpp"
#include "../../../desktop/state/FocusState.hpp"
#include "../../../desktop/state/ViewHitTester.hpp"
#include "../../../desktop/state/ViewState.hpp"
#include "../../../desktop/state/WindowState.hpp"
#include "../../../desktop/view/window/Window.hpp"
#include "../../../layout/LayoutManager.hpp"
#include "../../../sessionLock/SessionLockManager.hpp"
#include "../../../eventLoop/EventLoopManager.hpp"
#include "../../../fullscreen/FullscreenController.hpp"
#include "../../../output/Monitor.hpp"
#include "../../../protocols/LayerShell.hpp"
#include "../../../state/MonitorState.hpp"

#include <linux/input-event-codes.h>

#include <algorithm>
#include <cmath>

using namespace TitleBarDecor;

namespace {
    void toggleMaximize(PHLWINDOW window) {
        if (window)
            (void)Config::Actions::fullscreenWindow(Fullscreen::FSMODE_MAXIMIZED, true, window);
    }

    void minimizeWindow(PHLWINDOW window) {
        if (window)
            (void)Config::Actions::minimizeWindow(Config::Actions::TOGGLE_ACTION_ENABLE, window);
    }

    void animate(PHLWINDOW window) {
        if (const auto bar = window ? CTitleBar::of(window) : nullptr)
            bar->animate();
    }

    std::optional<Time::steady_dur> after(int ms) {
        return std::chrono::milliseconds(ms);
    }

    bool underShell(const Vector2D& pos) {
        const auto monitor = State::monitorState()->query().vec(pos).run();
        if (!monitor)
            return true;
        Vector2D local;
        PHLLS    layer;
        for (const auto level : {ZWLR_LAYER_SHELL_V1_LAYER_TOP, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY})
            if (Desktop::viewState()->hitTest().layerSurfaceAt(pos, &monitor->m_layerSurfaceLayers[level], &local, &layer))
                return true;
        return false;
    }

    PHLWINDOW windowAt(const Vector2D& pos) {
        if (underShell(pos))
            return nullptr;
        const auto props  = Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS | Desktop::View::ALLOW_FLOATING;
        auto       window = Desktop::viewState()->hitTest().windowAt(pos, props);
        if (!window)
            window = Desktop::viewState()->hitTest().windowAt({pos.x, pos.y + Style::height()}, props);
        return window && CTitleBar::of(window) ? window : nullptr;
    }

    void wait(PHLWINDOW window) {
        if (!hasState())
            return;
        auto& st = state();
        if (st.waiting.lock() == window)
            return;
        st.waiting = window;
        if (st.dwell)
            st.dwell->updateTimeout(window ? after(Style::dwell()) : std::nullopt);
    }

    void settle() {
        if (!hasState())
            return;
        auto&      st  = state();
        const auto out = st.revealed.lock();
        if (!st.linger)
            return;
        if (!out || st.hovered.lock() == out)
            st.linger->updateTimeout(std::nullopt);
        else if (!st.linger->armed())
            st.linger->updateTimeout(after(Style::linger()));
    }

    void onDwell() {
        if (!hasState())
            return;
        if (SessionLock::CSessionLockManager::locked()) {
            TitleBarDecor::Pointer::resetOnLock();
            return;
        }
        auto&      st  = state();
        const auto w   = st.waiting.lock();
        const auto bar = w ? CTitleBar::of(w) : nullptr;
        st.waiting.reset();
        if (!bar || !bar->revealsAt(st.pointer) || !st.held.empty())
            return;
        st.reveal(w);
        st.hover(w, bar->buttonAt(st.pointer) != -1);
    }

    void onLinger() {
        if (!hasState())
            return;
        auto&      st  = state();
        const auto out = st.revealed.lock();
        if (out && st.hovered.lock() != out)
            st.reveal(nullptr);
    }

    SP<EventLoop::CEventLoopTimer> makeTimer(void (*fire)()) {
        auto t = makeShared<EventLoop::CEventLoopTimer>(std::nullopt, [fire](SP<EventLoop::CEventLoopTimer>, void*) { fire(); }, nullptr);
        if (EventLoop::mgr())
            EventLoop::mgr()->addTimer(t);
        return t;
    }
}

void SState::hover(PHLWINDOW window, bool buttons) {
    const auto old = hovered.lock();
    if (old == window && overButtons == buttons)
        return;
    if (old != window)
        armed = -1;
    hovered     = window;
    overButtons = buttons;
    animate(old);
    animate(window);
}

void SState::reveal(PHLWINDOW window) {
    const auto old = revealed.lock();
    if (linger)
        linger->updateTimeout(std::nullopt);
    if (old == window)
        return;
    revealed = window;
    animate(old);
    animate(window);
}

void SState::clearGlyphCache() {
    glyphs.clear();
}

SP<Render::ITexture>& SState::cacheSlot(const SGlyphCacheKey& key, bool& inserted) {
    if (const auto it = glyphs.find(key); it != glyphs.end()) {
        inserted = false;
        return it->second;
    }
    if (glyphs.size() >= MAX_GLYPH_CACHE_ENTRIES)
        glyphs.clear();
    auto [it, didInsert] = glyphs.try_emplace(key);
    inserted             = didInsert;
    return it->second;
}

void TitleBarDecor::Pointer::init() {
    state().dwell  = makeTimer(onDwell);
    state().linger = makeTimer(onLinger);
}

void TitleBarDecor::Pointer::exit() {
    if (!hasState() || !EventLoop::mgr())
        return;
    auto& st = state();
    for (auto* t : {&st.dwell, &st.linger}) {
        if (*t) {
            EventLoop::mgr()->removeTimer(*t);
            t->reset();
        }
    }
}

void TitleBarDecor::Pointer::resetOnLock() {
    if (!hasState())
        return;
    auto& st = state();
    st.waiting.reset();
    if (st.dwell)
        st.dwell->updateTimeout(std::nullopt);
    if (st.linger)
        st.linger->updateTimeout(std::nullopt);
    st.dragging.reset();
    st.held.clear();
    st.armed = -1;
    st.hover(nullptr, false);
    st.reveal(nullptr);
}

void TitleBarDecor::Pointer::move(const Vector2D& pos, Event::SCallbackInfo& info) {
    if (!hasState())
        return;
    if (SessionLock::CSessionLockManager::locked()) {
        resetOnLock();
        return;
    }
    auto& st   = state();
    st.pointer = pos;
    if (info.cancelled) {
        st.hover(nullptr, false);
        wait(nullptr);
        settle();
        return;
    }

    const auto isDragging = [] { return Layout::mgr() && Layout::mgr()->dragController() && Layout::mgr()->dragController()->target(); };

    if (!isDragging()) {
        if (const auto w = st.dragging.lock()) {
            if (!std::ranges::contains(st.held, BTN_LEFT) || !validMapped(w)) {
                st.dragging.reset();
            } else if ((pos - st.dragStart).size() >= 4.0) {
                if (!Fullscreen::controller()->isFullscreen(w) || w->isFloating()) {
                    if (const auto bar = CTitleBar::of(w))
                        bar->placeUnderGrab(pos);
                    Layout::mgr()->beginDragTarget(w->layoutTarget(), MBIND_MOVE);
                }
                st.dragging.reset();
            }
        }
    }

    if (isDragging()) {
        if (st.hovered.lock() || st.overButtons) {
            st.hover(nullptr, false);
            settle();
        }
        if (st.waiting.lock())
            wait(nullptr);
        st.armed = -1;
        st.dragging.reset();
        return;
    }

    const auto window  = windowAt(pos);
    const auto bar     = window ? CTitleBar::of(window) : nullptr;
    const bool out     = bar && (bar->above() || st.revealed.lock() == window);
    auto       on      = out && bar->onBar(pos) ? window : nullptr;
    const bool holding = !st.held.empty();
    if (holding && on != st.hovered.lock())
        on = nullptr;

    st.hover(on, on && bar->buttonAt(pos) != -1);
    wait(!on && !holding && bar && bar->revealsAt(pos) ? window : nullptr);
    settle();
    if (st.armed != -1 && (!on || bar->buttonAt(pos) != st.armed || !std::ranges::contains(st.held, BTN_LEFT)))
        st.armed = -1;
}

void TitleBarDecor::Pointer::button(const IPointer::SButtonEvent& e, const Event::SCallbackInfo& info) {
    if (!hasState())
        return;
    if (SessionLock::CSessionLockManager::locked()) {
        resetOnLock();
        return;
    }
    auto& st = state();
    if (e.state == WL_POINTER_BUTTON_STATE_PRESSED) {
        if (info.cancelled)
            return;
        if (!std::ranges::contains(st.held, e.button))
            st.held.push_back(e.button);
        return;
    }

    std::erase(st.held, e.button);
    if (e.button == BTN_LEFT) {
        st.dragging.reset();
        if (st.armed != -1) {
            const auto w         = st.hovered.lock();
            const auto bar       = w ? CTitleBar::of(w) : nullptr;
            const bool visible   = bar && (bar->above() || st.revealed.lock() == w);
            const bool willClick = !info.cancelled && visible && bar->onBar(st.pointer) && bar->buttonAt(st.pointer) == st.armed;
            if (!willClick)
                st.armed = -1;
            else if (EventLoop::mgr()) {
                EventLoop::mgr()->doLater([] {
                    if (hasState() && !std::ranges::contains(state().held, BTN_LEFT))
                        state().armed = -1;
                });
            }
        }
    }
}

void TitleBarDecor::Pointer::modeChanged(PHLWINDOW window, bool floated) {
    const auto bar = CTitleBar::of(window);
    if (!bar || !hasState())
        return;
    auto& st = state();
    if (st.hovered.lock() == window)
        st.hover(nullptr, false);
    if (st.revealed.lock() == window)
        st.reveal(nullptr);
    if (st.waiting.lock() == window)
        wait(nullptr);
    bar->reposition();
    if (floated)
        bar->keepOnScreen();
    bar->animate();
}

bool CTitleBar::onInputOnDeco(const eInputType type, const Vector2D& pos, std::any data) {
    if (SessionLock::CSessionLockManager::locked() || type != INPUT_TYPE_BUTTON || !shown() || !barBox().containsPoint(pos) || !hasState())
        return false;

    auto&       st = state();
    const auto& e  = std::any_cast<const IPointer::SButtonEvent&>(data);
    if (e.button != BTN_LEFT)
        return true;

    if (e.state != WL_POINTER_BUTTON_STATE_PRESSED) {
        const int armed = st.armed;
        st.armed        = -1;
        st.dragging.reset();
        if (armed != -1 && armed == buttonAt(pos))
            act(armed);
        return true;
    }

    const auto w = m_window.lock();
    if (!w)
        return false;
    if (!Desktop::focusState()->isWindowActive(w))
        Desktop::focusState()->rawWindowFocus(w, Desktop::FOCUS_REASON_CLICK);
    if (w->isFloating())
        Desktop::windowState()->raise(w);

    const int btn = buttonAt(pos);
    st.hover(w, btn != -1);
    st.armed = btn;
    if (btn != -1) {
        m_lastClickMs = 0;
        return true;
    }

    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (m_lastClickMs != 0 && now - m_lastClickMs < 400 && std::abs(pos.x - m_lastClickPos.x) < 12 && std::abs(pos.y - m_lastClickPos.y) < 12) {
        m_lastClickMs = 0;
        st.dragging.reset();
        toggleMaximize(w);
        return true;
    }

    m_lastClickMs  = now;
    m_lastClickPos = pos;
    st.dragging    = w;
    st.dragStart   = pos;
    const auto bar = barBox();
    st.grab        = {bar.w > 0 ? (pos.x - bar.x) / bar.w : 0.5, pos.y - bar.y};
    return true;
}

void CTitleBar::act(int button) {
    const auto w = m_window.lock();
    if (!w)
        return;
    switch (button) {
        case 0: (void)Config::Actions::closeWindow(w); break;
        case 1: minimizeWindow(w); break;
        case 2: toggleMaximize(w); break;
    }
}
