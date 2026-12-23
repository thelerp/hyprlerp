#include "RenderJournal.hpp"

#include <algorithm>
#include <cmath>

using namespace Monitor;

namespace {
    std::chrono::nanoseconds mixDuration(std::chrono::nanoseconds a, std::chrono::nanoseconds b, double ratio) {
        return std::chrono::nanoseconds(static_cast<int64_t>(std::llround(a.count() * ratio + b.count() * (1.0 - ratio))));
    }
}

void CRenderJournal::record(std::chrono::nanoseconds renderTime, stc::time_point now, bool /*fromGpu*/) {
    if (renderTime.count() < 0)
        return;

    // Clamp outlier spikes (e.g. suspend/wake/client-fence stalls) to 50ms and enforce a 2ms floor
    // so light partial-damage frames cannot collapse predictions below GPU wakeup/commit overhead.
    renderTime = std::clamp(renderTime, std::chrono::nanoseconds(2'000'000), std::chrono::nanoseconds(50'000'000));

    if (!m_lastUpdate.has_value()) {
        m_lastUpdate  = now;
        m_ema         = renderTime;
        m_minEstimate = renderTime;
        m_samples[0]  = renderTime;
        m_next        = 1;
        m_count       = 1;
        return;
    }

    const auto dt = std::max(now - *m_lastUpdate, std::chrono::nanoseconds(0));
    m_lastUpdate  = now;

    // After a long idle gap (>500ms) the GPU wakes from RC6 and takes longer on the first frame;
    // reset the sliding window cleanly without poisoning variance for seconds.
    if (dt > std::chrono::milliseconds(500)) {
        m_ema         = mixDuration(renderTime, m_ema, 0.5);
        m_minEstimate = renderTime < m_minEstimate ? renderTime : mixDuration(renderTime, m_minEstimate, 0.25);
        m_samples[0]  = m_ema;
        m_next        = 1;
        m_count       = 1;
        return;
    }

    m_samples[m_next] = renderTime;
    m_next            = (m_next + 1) % WINDOW_SIZE;
    if (m_count < WINDOW_SIZE)
        ++m_count;

    constexpr double emaTimeConstantNs = 350'000'000.0;
    const double     emaRatio          = std::clamp(dt.count() / emaTimeConstantNs, 0.02, 0.5);
    m_ema                              = mixDuration(renderTime, m_ema, emaRatio);

    if (renderTime <= m_minEstimate) {
        m_minEstimate = renderTime;
    } else {
        constexpr double minDecayTimeConstantNs = 2'000'000'000.0;
        const double     minRatio               = std::clamp(dt.count() / minDecayTimeConstantNs, 0.005, 0.15);
        m_minEstimate                           = mixDuration(renderTime, m_minEstimate, minRatio);
    }
}

std::chrono::nanoseconds CRenderJournal::predicted() const {
    const size_t n = std::min(m_count, WINDOW_SIZE);
    if (n == 0)
        return std::chrono::nanoseconds(0);

    if (n == 1)
        return m_samples[0];

    std::array<std::chrono::nanoseconds, WINDOW_SIZE> sorted{};
    for (size_t i = 0; i < n; ++i)
        sorted[i] = m_samples[i];
    // Insertion sort over <= 16 samples avoids introsort/heapsort overhead and false -Warray-bounds warnings.
    for (size_t i = 1; i < n; ++i) {
        const auto key = sorted[i];
        size_t     j   = i;
        while (j > 0 && sorted[j - 1] > key) {
            sorted[j] = sorted[j - 1];
            --j;
        }
        sorted[j] = key;
    }

    // Trim the single highest outlier once we have >= 4 samples so an isolated client-fence stall
    // cannot disable JIT compositing for seconds, while >= 2 heavy frames raise prediction immediately.
    const size_t effectiveCount = n >= 4 ? (n - 1) : n;
    const auto   trimmedMax     = sorted[effectiveCount - 1];

    double       sum = 0.0;
    for (size_t i = 0; i < effectiveCount; ++i)
        sum += static_cast<double>(sorted[i].count());
    const double mean = sum / static_cast<double>(effectiveCount);

    double       sqDiff = 0.0;
    for (size_t i = 0; i < effectiveCount; ++i) {
        const double d = static_cast<double>(sorted[i].count()) - mean;
        sqDiff += d * d;
    }
    const double stdDev     = std::sqrt(sqDiff / static_cast<double>(effectiveCount));
    const auto   sigmaBound = std::chrono::nanoseconds(static_cast<int64_t>(std::llround(mean + 1.5 * stdDev)));

    return std::max(trimmedMax, sigmaBound);
}
