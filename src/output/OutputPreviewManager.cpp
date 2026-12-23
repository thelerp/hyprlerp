#include "OutputPreviewManager.hpp"

#include "Monitor.hpp"
#include "../config/shared/monitor/MonitorRuleManager.hpp"
#include "../debug/log/Logger.hpp"
#include "../event/EventBus.hpp"
#include "../eventLoop/EventLoopManager.hpp"
#include "../eventLoop/EventLoopTimer.hpp"
#include "../state/MonitorState.hpp"

#include <hyprutils/utils/ScopeGuard.hpp>

#include <algorithm>
#include <ranges>
#include <unordered_map>

using namespace Monitor;

UP<COutputPreviewManager>& Monitor::outputPreviewMgr() {
    static UP<COutputPreviewManager> p;
    return p;
}

COutputPreviewManager::COutputPreviewManager() {
    initEventListeners();
}

COutputPreviewManager::COutputPreviewManager(ApplyFn applyFn, SnapshotFn snapshotFn, ClockFn clockFn) :
    m_applyFn(std::move(applyFn)), m_snapshotFn(std::move(snapshotFn)), m_clockFn(std::move(clockFn)) {
    initEventListeners();
}

COutputPreviewManager::~COutputPreviewManager() {
    clearPending();
}

void COutputPreviewManager::initEventListeners() {
    if (!Event::bus())
        return;

    m_listeners.newMon     = Event::bus()->m_events.monitor.newMon.listen([this](PHLMONITOR) { onMonitorTopologyChanged(); });
    m_listeners.destroyMon = Event::bus()->m_events.monitor.destroyMon.listen([this](PHLMONITOR) { onMonitorTopologyChanged(); });
}

Time::steady_tp COutputPreviewManager::now() const {
    return m_clockFn ? m_clockFn() : Time::steadyNow();
}

std::vector<SOutputPreviewSnapshot> COutputPreviewManager::captureSnapshots() const {
    if (m_snapshotFn)
        return m_snapshotFn();

    std::vector<SOutputPreviewSnapshot> snapshots;
    if (State::monitorState()) {
        for (const auto& m : State::monitorState()->allMonitors()) {
            if (!m || m->m_isUnsafeFallback)
                continue;

            Config::CMonitorRule rule = m->m_activeMonitorRule;
            if (rule.m_name.empty())
                rule.m_name = m->m_name;
            rule.m_disabled = !m->m_enabled;

            snapshots.push_back(SOutputPreviewSnapshot{
                .monitorName = m->m_name,
                .rule        = std::move(rule),
                .enabled     = m->m_enabled && m->m_dpmsStatus,
                .position    = m->m_position,
            });
        }
    }

    if (snapshots.empty() && Config::monitorRuleMgr()) {
        for (const auto& rule : Config::monitorRuleMgr()->all()) {
            snapshots.push_back(SOutputPreviewSnapshot{
                .monitorName = rule.m_name,
                .rule        = rule,
                .enabled     = !rule.m_disabled,
                .position    = rule.m_offset,
            });
        }
    }

    return snapshots;
}

std::vector<Config::CMonitorRule> COutputPreviewManager::buildRollbackRules(const std::vector<SOutputPreviewSnapshot>& snapshots) const {
    if (!m_snapshotFn && Config::monitorRuleMgr() && !Config::monitorRuleMgr()->all().empty())
        return Config::monitorRuleMgr()->all();

    std::vector<Config::CMonitorRule> rules;
    rules.reserve(snapshots.size());
    for (const auto& snap : snapshots) {
        Config::CMonitorRule rule = snap.rule;
        if (rule.m_name.empty())
            rule.m_name = snap.monitorName;
        rule.m_disabled = !snap.enabled;
        rules.emplace_back(std::move(rule));
    }
    return rules;
}

bool COutputPreviewManager::validateCandidateRules(const std::vector<SOutputPreviewSnapshot>& snapshots, const std::vector<Config::CMonitorRule>& candidateRules) const {
    if (candidateRules.empty())
        return false;

    if (!snapshots.empty()) {
        size_t visibleCount = 0;
        for (const auto& snap : snapshots) {
            const Config::CMonitorRule* matched = nullptr;
            for (const auto& rule : candidateRules | std::views::reverse) {
                if (!rule.m_name.empty() && rule.m_name == snap.monitorName) {
                    matched = &rule;
                    break;
                }
            }
            if (!matched) {
                for (const auto& rule : candidateRules) {
                    if (rule.m_name.empty()) {
                        matched = &rule;
                        break;
                    }
                }
            }

            const bool willBeEnabled = matched ? !matched->m_disabled : snap.enabled;
            if (willBeEnabled)
                ++visibleCount;
        }
        return visibleCount > 0;
    }

    // No live monitor snapshot available: resolve last rule per target name.
    std::unordered_map<std::string, bool> effectiveDisabled;
    for (const auto& rule : candidateRules)
        effectiveDisabled[rule.m_name] = rule.m_disabled;

    return std::ranges::any_of(effectiveDisabled, [](const auto& kv) { return !kv.second; });
}

bool COutputPreviewManager::applyRules(const std::vector<Config::CMonitorRule>& rules) {
    m_applying = true;
    const Hyprutils::Utils::CScopeGuard applyingGuard([this] { m_applying = false; });

    if (m_applyFn)
        return m_applyFn(rules);

    if (!Config::monitorRuleMgr())
        return false;

    Config::monitorRuleMgr()->clear();
    for (const auto& rule : rules) {
        Config::CMonitorRule copy = rule;
        Config::monitorRuleMgr()->add(std::move(copy));
    }
    Config::monitorRuleMgr()->ensureMonitorStatus();

    if (State::monitorState() && !State::monitorState()->allMonitors().empty()) {
        const bool anyVisible = std::ranges::any_of(State::monitorState()->allMonitors(), [](const auto& m) {
            return m && !m->m_isUnsafeFallback && m->m_enabled && m->m_dpmsStatus;
        });
        if (!anyVisible)
            return false;
    }

    return true;
}

SPreviewResult COutputPreviewManager::beginPreview(const std::vector<Config::CMonitorRule>& candidateRules, std::chrono::milliseconds timeout) {
    if (m_pending)
        return {.ok = false, .id = 0, .error = "an output preview is already active"};

    if (timeout.count() <= 0)
        return {.ok = false, .id = 0, .error = "preview timeout must be positive"};

    const auto snapshots = captureSnapshots();
    if (!validateCandidateRules(snapshots, candidateRules))
        return {.ok = false, .id = 0, .error = "at least one display must remain enabled"};

    auto rollbackRules = buildRollbackRules(snapshots);

    if (!applyRules(candidateRules)) {
        if (!rollbackRules.empty())
            applyRules(rollbackRules);
        return {.ok = false, .id = 0, .error = "failed to apply output preview"};
    }

    const uint64_t id = ++m_nextId;
    auto           pending = makeUnique<SPendingPreview>();
    pending->id            = id;
    pending->deadline      = now() + timeout;
    pending->snapshots     = snapshots;
    pending->rollbackRules = std::move(rollbackRules);
    pending->timer         = makeShared<EventLoop::CEventLoopTimer>(
        timeout, [this, id](SP<EventLoop::CEventLoopTimer>, void*) { onTimeout(id); }, nullptr);

    if (EventLoop::mgr())
        EventLoop::mgr()->addTimer(pending->timer);

    m_pending = std::move(pending);
    return {.ok = true, .id = id, .error = {}};
}

bool COutputPreviewManager::confirmPreview(uint64_t id) {
    if (!m_pending || m_pending->id != id)
        return false;

    if (now() >= m_pending->deadline) {
        rollbackActive();
        return false;
    }

    clearPending();
    return true;
}

bool COutputPreviewManager::cancelPreview(uint64_t id) {
    if (!m_pending || m_pending->id != id)
        return false;

    return rollbackActive();
}

bool COutputPreviewManager::cancelActivePreview() {
    if (!m_pending)
        return false;

    return rollbackActive();
}

void COutputPreviewManager::onMonitorTopologyChanged() {
    if (m_applying || !m_pending)
        return;

    LOG(Log::DEBUG, "[OutputPreviewManager] cancelling active preview {} due to monitor topology change", m_pending->id);
    clearPending();
}

bool COutputPreviewManager::active() const {
    return m_pending != nullptr;
}

uint64_t COutputPreviewManager::activePreviewId() const {
    return m_pending ? m_pending->id : 0;
}

std::optional<Time::steady_tp> COutputPreviewManager::activeDeadline() const {
    if (!m_pending)
        return std::nullopt;
    return m_pending->deadline;
}

const std::vector<SOutputPreviewSnapshot>& COutputPreviewManager::pendingSnapshots() const {
    static const std::vector<SOutputPreviewSnapshot> EMPTY;
    return m_pending ? m_pending->snapshots : EMPTY;
}

bool COutputPreviewManager::rollbackActive() {
    if (!m_pending)
        return false;

    auto pending = std::move(m_pending);
    disarmTimer(pending->timer);

    const bool restored = applyRules(pending->rollbackRules);
    if (!restored)
        LOG(Log::ERR, "[OutputPreviewManager] failed to restore previous display configuration");
    return restored;
}

void COutputPreviewManager::clearPending() {
    if (!m_pending)
        return;

    auto pending = std::move(m_pending);
    disarmTimer(pending->timer);
}

void COutputPreviewManager::disarmTimer(SP<EventLoop::CEventLoopTimer>& timer) {
    if (!timer)
        return;

    timer->cancel();
    if (EventLoop::mgr())
        EventLoop::mgr()->removeTimer(timer);
    timer.reset();
}

void COutputPreviewManager::onTimeout(uint64_t id) {
    if (!m_pending || m_pending->id != id)
        return;

    LOG(Log::DEBUG, "[OutputPreviewManager] preview {} timed out, rolling back display configuration", id);
    rollbackActive();
}
