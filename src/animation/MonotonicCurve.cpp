#include "MonotonicCurve.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace Animation {

    CMonotonicCurve::CMonotonicCurve(const Hyprutils::Memory::CSharedPointer<Hyprutils::Animation::CBezierCurve>& bezier) {
        reset(bezier);
    }

    CMonotonicCurve::CMonotonicCurve(const std::function<double(double)>& evaluator) {
        reset(evaluator);
    }

    void CMonotonicCurve::reset(const Hyprutils::Memory::CSharedPointer<Hyprutils::Animation::CBezierCurve>& bezier) {
        m_bezier          = bezier;
        m_directEvaluator = nullptr;

        if (!bezier) {
            m_direct = true;
            return;
        }

        buildTable([bezier](double t) { return static_cast<double>(bezier->getYForPoint(static_cast<float>(t))); });
        if (!m_direct)
            m_bezier.reset();
    }

    void CMonotonicCurve::reset(const std::function<double(double)>& evaluator) {
        m_bezier.reset();
        m_directEvaluator = evaluator;

        if (!evaluator) {
            m_direct = true;
            return;
        }

        buildTable(evaluator);
        if (!m_direct)
            m_directEvaluator = nullptr;
    }

    void CMonotonicCurve::buildTable(const std::function<double(double)>& evaluator) {
        std::array<double, SAMPLE_COUNT + 1> raw{};
        raw.front() = 0.0;
        raw.back()  = 1.0;

        m_direct        = true;
        double previous = raw.front();

        for (std::size_t i = 1; i < SAMPLE_COUNT; ++i) {
            const double progress = static_cast<double>(i) / static_cast<double>(SAMPLE_COUNT);
            const double current  = evaluator(progress);
            if (!std::isfinite(current)) {
                m_bezier.reset();
                m_directEvaluator = nullptr;
                m_direct          = true;
                return;
            }
            raw[i] = current;
            if (current < previous || current < 0.0 || current > 1.0)
                m_direct = false;
            previous = current;
        }

        if (raw.back() < previous)
            m_direct = false;

        if (m_direct)
            return;

        double scale = 1.0;
        for (const double sample : raw)
            scale = std::max(scale, std::abs(sample));

        m_table.front() = 0.0;
        for (std::size_t i = 1; i <= SAMPLE_COUNT; ++i) {
            const double delta = std::abs(raw[i] / scale - raw[i - 1] / scale);
            m_table[i]         = m_table[i - 1] + delta;
        }

        const double total = m_table.back();
        if (!std::isfinite(total) || total <= std::numeric_limits<double>::epsilon()) {
            m_bezier.reset();
            m_directEvaluator = nullptr;
            m_direct          = true;
            return;
        }

        for (double& sample : m_table)
            sample /= total;

        m_table.front() = 0.0;
        m_table.back()  = 1.0;
    }

    double CMonotonicCurve::value(double progress) const {
        if (!std::isfinite(progress))
            return 0.0;

        const double linear = std::clamp(progress, 0.0, 1.0);
        if (linear <= 0.0)
            return 0.0;
        if (linear >= 1.0)
            return 1.0;

        if (m_direct) {
            if (m_bezier)
                return std::clamp(static_cast<double>(m_bezier->getYForPoint(static_cast<float>(linear))), 0.0, 1.0);
            if (m_directEvaluator)
                return std::clamp(m_directEvaluator(linear), 0.0, 1.0);
            return linear;
        }

        const double      sample   = linear * static_cast<double>(SAMPLE_COUNT);
        const std::size_t lower    = static_cast<std::size_t>(sample);
        const std::size_t upper    = std::min(lower + 1, SAMPLE_COUNT);
        const double      fraction = sample - static_cast<double>(lower);
        return std::lerp(m_table[lower], m_table[upper], fraction);
    }

}
