#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <optional>

namespace Monitor {
    // Bounded sliding-window + EMA render-time predictor (KWin RenderJournal style).
    // Trims isolated client-fence outlier spikes while reacting immediately to sustained heavy frames.
    class CRenderJournal {
      public:
        using stc = std::chrono::steady_clock;

        void                     record(std::chrono::nanoseconds renderTime, stc::time_point now, bool fromGpu = false);
        std::chrono::nanoseconds predicted() const;
        std::chrono::nanoseconds minEstimate() const {
            return m_minEstimate;
        }
        std::chrono::nanoseconds ema() const {
            return m_ema;
        }
        bool hasSamples() const {
            return m_count > 0;
        }

      private:
        static constexpr size_t                           WINDOW_SIZE = 16;

        std::chrono::nanoseconds                          m_ema{0};
        std::chrono::nanoseconds                          m_minEstimate{0};
        std::array<std::chrono::nanoseconds, WINDOW_SIZE> m_samples{};
        size_t                                            m_next  = 0;
        size_t                                            m_count = 0;
        std::optional<stc::time_point>                    m_lastUpdate;
    };
}
