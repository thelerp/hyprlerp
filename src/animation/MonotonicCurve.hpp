#pragma once

#include <hyprutils/animation/BezierCurve.hpp>
#include <hyprutils/memory/SharedPtr.hpp>

#include <array>
#include <cstddef>
#include <functional>

namespace Animation {

    // Projects an arbitrary easing curve onto a strictly non-decreasing [0, 1] curve
    // by integrating cumulative scaled travel when overshoot or reversal is detected.
    // Curves already monotonic within [0, 1] take a direct zero-table fast path.
    class CMonotonicCurve {
      public:
        static constexpr std::size_t SAMPLE_COUNT = 512;

        CMonotonicCurve() = default;
        explicit CMonotonicCurve(const Hyprutils::Memory::CSharedPointer<Hyprutils::Animation::CBezierCurve>& bezier);
        explicit CMonotonicCurve(const std::function<double(double)>& evaluator);

        void   reset(const Hyprutils::Memory::CSharedPointer<Hyprutils::Animation::CBezierCurve>& bezier);
        void   reset(const std::function<double(double)>& evaluator);

        bool   isDirect() const {
            return m_direct;
        }

        double value(double progress) const;

      private:
        void                                                                    buildTable(const std::function<double(double)>& evaluator);

        Hyprutils::Memory::CSharedPointer<Hyprutils::Animation::CBezierCurve>   m_bezier;
        std::function<double(double)>                                           m_directEvaluator;
        std::array<double, SAMPLE_COUNT + 1>                                    m_table{};
        bool                                                                    m_direct = true;
    };

}
