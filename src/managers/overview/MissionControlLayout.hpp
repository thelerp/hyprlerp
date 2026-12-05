#pragma once

#include <hyprutils/math/Box.hpp>
#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

namespace Overview {

    struct SExposeInput {
        double width  = 960.0;
        double height = 640.0;
    };

    // Packs windows into 1..5 non-overlapping rows preserving each window's aspect ratio,
    // maximizing total rendered area, and centering rows inside `area`.
    inline std::vector<Hyprutils::Math::CBox> computeExposeLayout(const std::vector<SExposeInput>& items, const Hyprutils::Math::CBox& area, double gap = 24.0,
                                                                  double maxScale = 0.90) {
        using Hyprutils::Math::CBox;

        const size_t n = items.size();
        if (n == 0 || area.w <= 1.0 || area.h <= 1.0)
            return {};

        std::vector<double> ws(n), hs(n), aspects(n);
        double              totalAspect = 0.0;
        for (size_t i = 0; i < n; ++i) {
            ws[i]      = std::max(120.0, items[i].width);
            hs[i]      = std::max(90.0, items[i].height);
            aspects[i] = ws[i] / hs[i];
            totalAspect += aspects[i];
        }

        const size_t                        maxRows = std::min<size_t>(n, 5);
        double                              bestScore = -1.0;
        std::vector<CBox>                   bestRects(n);
        std::vector<CBox>                   candidate(n);
        std::vector<std::pair<size_t, size_t>> rows;
        std::vector<double>                 rowHeights;
        rows.reserve(maxRows);
        rowHeights.reserve(maxRows);

        for (size_t numRows = 1; numRows <= maxRows; ++numRows) {
            // Partition items into contiguous [begin, end) row spans balanced by aspect ratio.
            rows.clear();
            const double targetPerRow = totalAspect / static_cast<double>(numRows);
            size_t       rowStart     = 0;
            double       acc          = 0.0;

            for (size_t i = 0; i < n; ++i) {
                const size_t rowsLeftAfter = numRows - rows.size() - 1;
                const size_t itemsLeft     = n - i;
                if (rowsLeftAfter > 0 && itemsLeft == rowsLeftAfter + 1 && i > rowStart) {
                    rows.emplace_back(rowStart, i);
                    rowStart = i;
                    acc      = 0.0;
                }

                acc += aspects[i];
                const size_t remRows  = numRows - rows.size() - 1;
                const size_t remItems = n - i - 1;
                if (remRows > 0 && acc >= targetPerRow * 0.92 && remItems >= remRows) {
                    rows.emplace_back(rowStart, i + 1);
                    rowStart = i + 1;
                    acc      = 0.0;
                }
            }
            if (rowStart < n)
                rows.emplace_back(rowStart, n);
            if (rows.size() != numRows)
                continue;

            rowHeights.assign(numRows, 0.0);
            double sumRowH = 0.0;
            bool   valid   = true;

            for (size_t ri = 0; ri < numRows; ++ri) {
                const auto [begin, end] = rows[ri];
                if (begin >= end) {
                    valid = false;
                    break;
                }
                double sumA = 0.0;
                double maxH = 0.0;
                for (size_t idx = begin; idx < end; ++idx) {
                    sumA += aspects[idx];
                    maxH = std::max(maxH, hs[idx] * maxScale);
                }
                const double availW = std::max(40.0, area.w - gap * static_cast<double>(end - begin - 1));
                rowHeights[ri]      = std::min(availW / std::max(0.1, sumA), maxH);
                sumRowH += rowHeights[ri];
            }

            if (!valid || sumRowH <= 1.0)
                continue;

            const double availH      = std::max(40.0, area.h - gap * static_cast<double>(numRows - 1));
            const double vScale      = std::min(1.0, availH / sumRowH);
            double       totalBlockH = gap * static_cast<double>(numRows - 1);
            for (double& rh : rowHeights) {
                rh *= vScale;
                totalBlockH += rh;
            }

            double score = 0.0;
            double curY  = area.y + (area.h - totalBlockH) * 0.5;

            for (size_t ri = 0; ri < numRows; ++ri) {
                const auto [begin, end] = rows[ri];
                const double rh         = rowHeights[ri];

                double rowW = gap * static_cast<double>(end - begin - 1);
                for (size_t idx = begin; idx < end; ++idx) {
                    const double s = std::min(maxScale, rh / hs[idx]);
                    rowW += ws[idx] * s;
                }

                double curX = area.x + (area.w - rowW) * 0.5;
                for (size_t idx = begin; idx < end; ++idx) {
                    const double s    = std::min(maxScale, rh / hs[idx]);
                    const double iw   = ws[idx] * s;
                    const double ih   = hs[idx] * s;
                    const double yOff = (rh - ih) * 0.5;
                    candidate[idx]    = CBox{std::round(curX), std::round(curY + yOff), std::round(iw), std::round(ih)};
                    score += iw * ih;
                    curX += iw + gap;
                }
                curY += rh + gap;
            }

            if (score > bestScore) {
                bestScore = score;
                bestRects = candidate;
            }
        }

        return bestRects;
    }

    inline Hyprutils::Math::CBox lerpBox(const Hyprutils::Math::CBox& a, const Hyprutils::Math::CBox& b, double t) {
        return {
            a.x + (b.x - a.x) * t,
            a.y + (b.y - a.y) * t,
            a.w + (b.w - a.w) * t,
            a.h + (b.h - a.h) * t,
        };
    }

} // namespace Overview
