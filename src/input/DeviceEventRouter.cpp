#include "DeviceEventRouter.hpp"
#include "InputManager.hpp"
#include "../actions/Actions.hpp"
#include "../Compositor.hpp"
#include "../config/ConfigValue.hpp"
#include "../debug/log/Logger.hpp"
#include "../devices/IPointer.hpp"
#include "../devices/ITouch.hpp"
#include "../devices/Tablet.hpp"
#include "../protocols/IdleNotify.hpp"
#include "../seat/SeatManager.hpp"

using namespace Input;

static void wakeDpmsOnPointer(bool enabled = true) {
    if (!enabled)
        return;

    static auto PMOUSEDPMS = CConfigValue<Config::BOOL>("misc:mouse_move_enables_dpms");
    PROTO::idle->onActivity();
    if (*PMOUSEDPMS) // NOLINTNEXTLINE
        Actions::dpms(Actions::TOGGLE_ACTION_ENABLE, std::nullopt);
}

void CDeviceEventRouter::attachPointer(SP<IPointer> pointer) {
    if (!pointer)
        return;

    //
    auto listener = m_pointerListeners.emplace_back(makeShared<SPointerListener>());

    listener->pointer = pointer;

    listener->destroy = pointer->m_events.destroy.listen([this] { detachPointer(nullptr); });
    listener->motion  = pointer->m_pointerEvents.motion.listen([](const IPointer::SMotionEvent& event) {
        if (!Core::compositor()->m_dpmsStateOn) {
            wakeDpmsOnPointer();
            return;
        }

        Input::mgr()->onMouseMoved(event);
        PROTO::idle->onActivity();
    });

    listener->motionAbsolute = pointer->m_pointerEvents.motionAbsolute.listen([](const IPointer::SMotionAbsoluteEvent& event) {
        if (!Core::compositor()->m_dpmsStateOn) {
            wakeDpmsOnPointer();
            return;
        }

        Input::mgr()->onMouseWarp(event);
        PROTO::idle->onActivity();
    });

    listener->button = pointer->m_pointerEvents.button.listen([this, weak = WP<IPointer>(pointer)](const IPointer::SButtonEvent& event) {
        if (event.state == WL_POINTER_BUTTON_STATE_RELEASED && m_dpmsSwallowedButtons.erase(event.button) > 0)
            return;

        if (!Core::compositor()->m_dpmsStateOn) {
            wakeDpmsOnPointer();
            if (event.state == WL_POINTER_BUTTON_STATE_PRESSED) {
                m_dpmsSwallowedButtons.insert(event.button);
                return;
            }
        }

        Input::mgr()->onMouseButton(event, weak.lock());
        PROTO::idle->onActivity();
    });

    listener->axis  = pointer->m_pointerEvents.axis.listen([weak = WP<IPointer>(pointer)](const IPointer::SAxisEvent& event) {
        if (!Core::compositor()->m_dpmsStateOn) {
            wakeDpmsOnPointer();
            return;
        }

        Input::mgr()->onMouseWheel(event, weak.lock());
        PROTO::idle->onActivity();
    });
    listener->frame = pointer->m_pointerEvents.frame.listen([] {
        if (!Core::compositor()->m_dpmsStateOn)
            return;
        Input::mgr()->onPointerFrame();
    });

    listener->swipeBegin = pointer->m_pointerEvents.swipeBegin.listen([this](const IPointer::SSwipeBeginEvent& event) {
        if (!Core::compositor()->m_dpmsStateOn) {
            wakeDpmsOnPointer();
            m_dpmsSwallowedSwipe = true;
            return;
        }

        m_dpmsSwallowedSwipe = false;
        Input::mgr()->onSwipeBegin(event);
        PROTO::idle->onActivity();
    });

    listener->swipeEnd = pointer->m_pointerEvents.swipeEnd.listen([this](const IPointer::SSwipeEndEvent& event) {
        if (m_dpmsSwallowedSwipe) {
            m_dpmsSwallowedSwipe = false;
            return;
        }

        Input::mgr()->onSwipeEnd(event);
        PROTO::idle->onActivity();
    });

    listener->swipeUpdate = pointer->m_pointerEvents.swipeUpdate.listen([this](const IPointer::SSwipeUpdateEvent& event) {
        if (m_dpmsSwallowedSwipe || !Core::compositor()->m_dpmsStateOn)
            return;
        Input::mgr()->onSwipeUpdate(event);
        PROTO::idle->onActivity();
    });

    listener->pinchBegin = pointer->m_pointerEvents.pinchBegin.listen([this](const IPointer::SPinchBeginEvent& event) {
        if (!Core::compositor()->m_dpmsStateOn) {
            wakeDpmsOnPointer();
            m_dpmsSwallowedPinch = true;
            return;
        }

        m_dpmsSwallowedPinch = false;
        Input::mgr()->onPinchBegin(event);
        PROTO::idle->onActivity();
    });

    listener->pinchEnd = pointer->m_pointerEvents.pinchEnd.listen([this](const IPointer::SPinchEndEvent& event) {
        if (m_dpmsSwallowedPinch) {
            m_dpmsSwallowedPinch = false;
            return;
        }

        Input::mgr()->onPinchEnd(event);

        PROTO::idle->onActivity();
    });

    listener->pinchUpdate = pointer->m_pointerEvents.pinchUpdate.listen([this](const IPointer::SPinchUpdateEvent& event) {
        if (m_dpmsSwallowedPinch || !Core::compositor()->m_dpmsStateOn)
            return;
        Input::mgr()->onPinchUpdate(event);

        PROTO::idle->onActivity();
    });

    listener->holdBegin = pointer->m_pointerEvents.holdBegin.listen([this](const IPointer::SHoldBeginEvent& event) {
        if (!Core::compositor()->m_dpmsStateOn) {
            wakeDpmsOnPointer();
            m_dpmsSwallowedHold = true;
            return;
        }

        m_dpmsSwallowedHold = false;
        Input::mgr()->onHoldBegin(event);
        PROTO::idle->onActivity();
    });

    listener->holdEnd = pointer->m_pointerEvents.holdEnd.listen([this](const IPointer::SHoldEndEvent& event) {
        if (m_dpmsSwallowedHold) {
            m_dpmsSwallowedHold = false;
            return;
        }

        Input::mgr()->onHoldEnd(event);
        PROTO::idle->onActivity();
    });

    LOG(Log::DEBUG, "Attached pointer {} to global", pointer->m_hlName);
}

void CDeviceEventRouter::attachTouch(SP<ITouch> touch) {
    if (!touch)
        return;

    //
    auto listener = m_touchListeners.emplace_back(makeShared<STouchListener>());

    listener->touch = touch;

    listener->destroy = touch->m_events.destroy.listen([this] { detachTouch(nullptr); });

    listener->down = touch->m_touchEvents.down.listen([this](const ITouch::SDownEvent& event) {
        if (!Core::compositor()->m_dpmsStateOn) {
            wakeDpmsOnPointer();
            m_dpmsSwallowedTouches.insert(event.touchID);
            return;
        }

        Input::mgr()->onTouchDown(event);
        PROTO::idle->onActivity();
    });

    listener->up = touch->m_touchEvents.up.listen([this, weak = WP<ITouch>(touch)](const ITouch::SUpEvent& event) {
        if (m_dpmsSwallowedTouches.erase(event.touchID) > 0)
            return;

        Input::mgr()->onTouchUp(event, weak.lock());
        PROTO::idle->onActivity();
    });

    listener->motion = touch->m_touchEvents.motion.listen([this, weak = WP<ITouch>(touch)](const ITouch::SMotionEvent& event) {
        if (m_dpmsSwallowedTouches.contains(event.touchID) || !Core::compositor()->m_dpmsStateOn)
            return;

        Input::mgr()->onTouchMove(event, weak.lock());
        PROTO::idle->onActivity();
    });

    listener->cancel = touch->m_touchEvents.cancel.listen([this, weak = WP<ITouch>(touch)](const ITouch::SCancelEvent& event) {
        m_dpmsSwallowedTouches.clear();
        Input::mgr()->onTouchCancel(event, weak.lock());
    });

    listener->frame = touch->m_touchEvents.frame.listen([] {
        if (!Core::compositor()->m_dpmsStateOn)
            return;
        Seat::mgr()->sendTouchFrame();
    });

    LOG(Log::DEBUG, "Attached touch {} to global", touch->m_hlName);
}

void CDeviceEventRouter::attachTablet(SP<CTablet> tablet) {
    if (!tablet)
        return;

    //
    auto listener = m_tabletListeners.emplace_back(makeShared<STabletListener>());

    listener->tablet = tablet;

    listener->destroy = tablet->m_events.destroy.listen([this] { detachTablet(nullptr); });

    listener->axis = tablet->m_tabletEvents.axis.listen([](const CTablet::SAxisEvent& event) {
        if (!Core::compositor()->m_dpmsStateOn) {
            wakeDpmsOnPointer(event.tablet->m_enabled);
            return;
        }

        Input::mgr()->onTabletAxis(event);

        if (!event.tablet->m_enabled)
            return;

        PROTO::idle->onActivity();
    });

    listener->proximity = tablet->m_tabletEvents.proximity.listen([](const CTablet::SProximityEvent& event) {
        if (!Core::compositor()->m_dpmsStateOn) {
            if (event.tablet->m_enabled)
                PROTO::idle->onActivity();
            return;
        }

        Input::mgr()->onTabletProximity(event);

        if (!event.tablet->m_enabled)
            return;

        PROTO::idle->onActivity();
    });

    listener->tip = tablet->m_tabletEvents.tip.listen([this](const CTablet::STipEvent& event) {
        if (!event.in && m_dpmsSwallowedTabletTip) {
            m_dpmsSwallowedTabletTip = false;
            return;
        }

        if (!Core::compositor()->m_dpmsStateOn) {
            wakeDpmsOnPointer(event.tablet->m_enabled);
            if (event.in) {
                m_dpmsSwallowedTabletTip = true;
                return;
            }
        }

        Input::mgr()->onTabletTip(event);

        if (!event.tablet->m_enabled)
            return;

        PROTO::idle->onActivity();
    });

    listener->button = tablet->m_tabletEvents.button.listen([this](const CTablet::SButtonEvent& event) {
        if (!event.down && m_dpmsSwallowedTabletButtons.erase(event.button) > 0)
            return;

        if (!Core::compositor()->m_dpmsStateOn) {
            wakeDpmsOnPointer(event.tablet->m_enabled);
            if (event.down) {
                m_dpmsSwallowedTabletButtons.insert(event.button);
                return;
            }
        }

        Input::mgr()->onTabletButton(event);

        if (!event.tablet->m_enabled)
            return;

        PROTO::idle->onActivity();
    });
    // clang-format on

    LOG(Log::DEBUG, "Attached tablet {} to global", tablet->m_hlName);
}

void CDeviceEventRouter::detachPointer(SP<IPointer> pointer) {
    std::erase_if(m_pointerListeners, [pointer](const auto& e) { return e->pointer.expired() || e->pointer == pointer; });
}

void CDeviceEventRouter::detachTouch(SP<ITouch> touch) {
    std::erase_if(m_touchListeners, [touch](const auto& e) { return e->touch.expired() || e->touch == touch; });
}

void CDeviceEventRouter::detachTablet(SP<CTablet> tablet) {
    std::erase_if(m_tabletListeners, [tablet](const auto& e) { return e->tablet.expired() || e->tablet == tablet; });
}
