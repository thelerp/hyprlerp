#include "WindowBackend.hpp"

#include <algorithm>
#include <cstddef>

using namespace Desktop::View;

IWindowBackend::IWindowBackend() = default;

IWindowBackend::~IWindowBackend() = default;

bool IWindowBackend::isX11() const {
    return type() == eBackendType::WINDOW_BACKEND_X11;
}

static bool serialLessOrEqual(uint32_t lhs, uint32_t rhs) {
    return static_cast<int32_t>(lhs - rhs) <= 0;
}

void CWindowConfigureAckTracker::add(uint32_t serial, const Vector2D& size) {
    if (!m_pending.empty() && m_pending.back().first == serial) {
        m_pending.back().second = size;
        return;
    }

    if (m_pending.size() >= MAX_PENDING) {
        const auto DROP = static_cast<std::ptrdiff_t>(m_pending.size() - MAX_PENDING + 1);
        m_pending.erase(m_pending.begin(), m_pending.begin() + DROP);
    }

    m_pending.emplace_back(serial, size);
}

std::optional<Vector2D> CWindowConfigureAckTracker::acknowledge(uint32_t serial) {
    const auto ACK = std::find_if(m_pending.rbegin(), m_pending.rend(), [serial](const auto& configure) { return serialLessOrEqual(configure.first, serial); });
    if (ACK == m_pending.rend())
        return std::nullopt;

    const auto ACKED_SERIAL = ACK->first;
    const auto ACKED_SIZE   = ACK->second;
    std::erase_if(m_pending, [ACKED_SERIAL](const auto& configure) { return serialLessOrEqual(configure.first, ACKED_SERIAL); });
    return ACKED_SIZE;
}

void CWindowConfigureAckTracker::clear() {
    m_pending.clear();
}

bool CWindowConfigureAckTracker::empty() const {
    return m_pending.empty();
}

bool CWindowConfigureAckTracker::hasSized() const {
    return std::ranges::any_of(m_pending, [](const auto& configure) { return configure.second.x > 0 && configure.second.y > 0; });
}

size_t CWindowConfigureAckTracker::size() const {
    return m_pending.size();
}
