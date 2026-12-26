#include "S2.hpp"

#include <algorithm>
#include <format>
#include <optional>
#include <string_view>

#include "../../eventLoop/EventLoopManager.hpp"
#include "Unix.hpp"
#include "../../event/EventBus.hpp"

using namespace IPC;
using namespace IPC::Socket2;

static constexpr size_t MAX_LAST_DELIVERED_KEYS = 256;

UP<CSocket2>&           IPC::Socket2::sock() {
    static UP<CSocket2> p;
    return p;
}

CSocket2::CSocket2() : m_impl(makeUnique<CUnixImpl>()) {
    m_submapListener = Event::bus()->m_events.keybinds.submap.listen([this](const std::string& submap) { postEvent({.event = "submap", .data = submap}); });
}

CSocket2::~CSocket2() {
    if (m_flushSeq != 0 && EventLoop::mgr()) {
        EventLoop::mgr()->removeDoLater(m_flushSeq);
        m_flushSeq = 0;
    }
    m_pending.clear();
}

static std::string_view prefixBeforeComma(std::string_view data) {
    const auto comma = data.find(',');
    return comma == std::string_view::npos ? data : data.substr(0, comma);
}

static std::optional<std::string> coalesceKeyFor(std::string_view event, std::string_view data) {
    if (event == "activewindow" || event == "activewindowv2" || event == "focusedmon" || event == "focusedmonv2")
        return std::string{event};

    if (event == "dockbusy")
        return std::format("dockbusy:{}", prefixBeforeComma(data));

    if (event == "windowtitlev2")
        return std::format("windowtitlev2:{}", prefixBeforeComma(data));

    return std::nullopt;
}

static std::string formatEvent(SEvent&& event) {
    std::string_view data        = event.data;
    const auto       LEN         = event.event.length();
    auto             eventString = std::format("{}>>{}\n", std::move(event.event), data.substr(0, 1024));
    std::replace(eventString.begin() + LEN + 2, eventString.end() - 1, '\n', ' ');
    return eventString;
}

void CSocket2::flushPending() {
    if (m_flushSeq != 0) {
        if (EventLoop::mgr())
            EventLoop::mgr()->removeDoLater(m_flushSeq);
        m_flushSeq = 0;
    }

    if (m_pending.empty())
        return;

    auto pending = std::move(m_pending);
    m_pending.clear();

    for (auto& entry : pending) {
        if (const auto it = m_lastDelivered.find(entry.key); it != m_lastDelivered.end() && it->second == entry.formatted)
            continue;

        if (m_lastDelivered.size() >= MAX_LAST_DELIVERED_KEYS && !m_lastDelivered.contains(entry.key))
            m_lastDelivered.clear();

        m_lastDelivered[entry.key] = entry.formatted;
        m_impl->send(std::move(entry.formatted));
    }
}

void CSocket2::postEvent(SEvent&& event) {
    auto key = coalesceKeyFor(event.event, event.data);
    if (!key) {
        flushPending();

        if (event.event == "closewindow")
            m_lastDelivered.erase(std::format("windowtitlev2:{}", event.data));
        else if (event.event == "monitorremoved")
            m_lastDelivered.erase(std::format("dockbusy:{}", event.data));

        auto str = formatEvent(std::move(event));
        m_impl->send(std::move(str));
        return;
    }

    auto formatted = formatEvent(std::move(event));

    for (auto& entry : m_pending) {
        if (entry.key == *key) {
            entry.formatted = std::move(formatted);
            return;
        }
    }

    if (const auto it = m_lastDelivered.find(*key); it != m_lastDelivered.end() && it->second == formatted)
        return;

    m_pending.emplace_back(SPendingEvent{.key = std::move(*key), .formatted = std::move(formatted)});

    if (m_flushSeq == 0) {
        if (EventLoop::mgr()) {
            m_flushSeq = EventLoop::mgr()->doLater([this] {
                m_flushSeq = 0;
                flushPending();
            });
        } else {
            flushPending();
        }
    }
}
