#pragma once

#include "OutputConfigTransaction.hpp"
#include "../config/shared/monitor/MonitorRule.hpp"
#include "../helpers/math/Math.hpp"
#include "../helpers/memory/Memory.hpp"
#include "../helpers/signal/Signal.hpp"
#include "../helpers/time/Time.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace EventLoop {
    class CEventLoopTimer;
}

namespace Monitor {
    struct SOutputPreviewSnapshot {
        std::string          monitorName;
        Config::CMonitorRule rule;
        bool                 enabled = true;
        Vector2D             position;
    };

    struct SPreviewResult {
        bool        ok = false;
        uint64_t    id = 0;
        std::string error;
    };

    class COutputPreviewManager {
      public:
        using ApplyFn    = std::function<bool(const std::vector<Config::CMonitorRule>&)>;
        using SnapshotFn = std::function<std::vector<SOutputPreviewSnapshot>()>;
        using ClockFn    = std::function<Time::steady_tp()>;

        static constexpr std::chrono::milliseconds DEFAULT_TIMEOUT{15000};
        static constexpr std::chrono::milliseconds MAX_PREVIEW_TIMEOUT{std::chrono::seconds{300}};

        COutputPreviewManager();
        explicit COutputPreviewManager(ApplyFn applyFn, SnapshotFn snapshotFn = {}, ClockFn clockFn = {});
        ~COutputPreviewManager();

        COutputPreviewManager(const COutputPreviewManager&)            = delete;
        COutputPreviewManager& operator=(const COutputPreviewManager&) = delete;

        SPreviewResult                             beginPreview(const std::vector<Config::CMonitorRule>& candidateRules,
                                                                std::chrono::milliseconds                 timeout = DEFAULT_TIMEOUT);
        bool                                       confirmPreview(uint64_t id, std::string* errOut = nullptr);
        bool                                       cancelPreview(uint64_t id);
        bool                                       cancelActivePreview();
        void                                       onMonitorTopologyChanged(bool allowRescue = false);

        bool                                       active() const;
        bool                                       hasActivePreview() const {
            return active();
        }
        uint64_t                                   activePreviewId() const;
        std::optional<Time::steady_tp>             activeDeadline() const;
        int64_t                                    remainingMs() const;
        const std::vector<SOutputPreviewSnapshot>& pendingSnapshots() const;

      private:
        struct SPendingPreview {
            uint64_t                            id = 0;
            Time::steady_tp                     deadline{};
            std::vector<SOutputPreviewSnapshot> snapshots;
            std::vector<Config::CMonitorRule>   rollbackRules;
            SOutputConfigSnapshot               snapshot;
            bool                                usedTransaction = false;
            SP<EventLoop::CEventLoopTimer>      timer;
        };

        void                                initEventListeners();
        Time::steady_tp                     now() const;
        std::vector<SOutputPreviewSnapshot> captureSnapshots() const;
        std::vector<Config::CMonitorRule>   buildRollbackRules(const std::vector<SOutputPreviewSnapshot>& snapshots) const;
        bool                                validateCandidateRules(const std::vector<SOutputPreviewSnapshot>& snapshots,
                                                                   const std::vector<Config::CMonitorRule>&   candidateRules) const;
        bool                                applyRules(const std::vector<Config::CMonitorRule>& rules);
        bool                                rollbackActive();
        void                                clearPending();
        void                                disarmTimer(SP<EventLoop::CEventLoopTimer>& timer);
        void                                handleTimeoutRollback(uint64_t id);
        void                                onTimeout(uint64_t id);

        ApplyFn                             m_applyFn;
        SnapshotFn                          m_snapshotFn;
        ClockFn                             m_clockFn;
        UP<SPendingPreview>                 m_pending;
        uint64_t                            m_nextId   = 0;
        bool                                m_applying = false;

        struct {
            CHyprSignalListener newMon;
            CHyprSignalListener destroyMon;
        } m_listeners;
    };

    UP<COutputPreviewManager>&                                         outputPreviewMgr();
    COutputPreviewManager*                                             ensureOutputPreviewMgr();
    std::expected<Config::CMonitorRule, std::string>                   parseMonitorRuleSpec(std::string_view spec);
    std::expected<std::vector<Config::CMonitorRule>, std::string>      parseMonitorRuleList(std::string_view specs);
}
