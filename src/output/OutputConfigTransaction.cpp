#include "OutputConfigTransaction.hpp"

#include "Monitor.hpp"
#include "../config/shared/monitor/MonitorRuleManager.hpp"
#include "../debug/log/Logger.hpp"
#include "../desktop/state/WindowState.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../state/MonitorLayoutController.hpp"
#include "../state/MonitorState.hpp"

#include <algorithm>
#include <climits>
#include <cmath>
#include <format>
#include <ranges>
#include <unordered_map>
#include <vector>

using namespace Monitor;

namespace {
    bool isSpecialResolutionSentinel(const Vector2D& res) {
        return res == Vector2D(0, 0) || res == Vector2D(-1, -1) || res == Vector2D(-1, -2) || res == Vector2D(-1, -3);
    }

    SOutputConfigResult validateSingleRule(const Config::CMonitorRule& rule, std::string_view label) {
        if (rule.m_disabled)
            return {.ok = true, .error = {}};

        const std::string target = label.empty() ? (rule.m_name.empty() ? std::string{"default"} : rule.m_name) : std::string{label};

        // -1.F is the auto-scale sentinel in CMonitorRule; explicit scales must be finite and strictly positive.
        if (!std::isfinite(rule.m_scale) || (rule.m_scale <= 0.F && rule.m_scale != -1.F))
            return {.ok = false, .error = std::format("invalid scale {} for monitor {}", rule.m_scale, target)};

        const int transformInt = sc<int>(rule.m_transform);
        if (transformInt < 0 || transformInt > 7)
            return {.ok = false, .error = std::format("invalid transform {} for monitor {}", transformInt, target)};

        if (!std::isfinite(rule.m_resolution.x) || !std::isfinite(rule.m_resolution.y))
            return {.ok = false, .error = std::format("non-finite resolution for monitor {}", target)};

        if (!isSpecialResolutionSentinel(rule.m_resolution) && (rule.m_resolution.x <= 0.0 || rule.m_resolution.y <= 0.0))
            return {.ok = false, .error = std::format("invalid resolution {}x{} for monitor {}", rule.m_resolution.x, rule.m_resolution.y, target)};

        if (!std::isfinite(rule.m_refreshRate) || rule.m_refreshRate < 0.F)
            return {.ok = false, .error = std::format("invalid refresh rate {} for monitor {}", rule.m_refreshRate, target)};

        return {.ok = true, .error = {}};
    }

    bool hasMirrorCycle(const std::unordered_map<std::string, std::string>& edges) {
        // 0 = unvisited, 1 = visiting, 2 = visited
        std::unordered_map<std::string, uint8_t> color;

        auto                                     dfs = [&](auto&& self, const std::string& node) -> bool {
            color[node] = 1;
            if (const auto it = edges.find(node); it != edges.end()) {
                const auto& next = it->second;
                const auto  c    = color[next];
                if (c == 1)
                    return true;
                if (c == 0 && self(self, next))
                    return true;
            }
            color[node] = 2;
            return false;
        };

        for (const auto& [src, _] : edges) {
            if (color[src] == 0 && dfs(dfs, src))
                return true;
        }
        return false;
    }

    Config::CMonitorRule makeDefaultFallbackRule() {
        Config::CMonitorRule fallback;
        fallback.m_autoDir    = Config::DIR_AUTO_RIGHT;
        fallback.m_name       = "";
        fallback.m_resolution = Vector2D{};
        fallback.m_offset     = Vector2D{-INT32_MAX, -INT32_MAX};
        fallback.m_scale      = -1;
        return fallback;
    }
}

Config::CMonitorRule Monitor::applyWlrOutputStateToRule(Config::CMonitorRule rule, const SWlrManagerSavedOutputState& state, std::string_view monitorName) {
    if (!monitorName.empty())
        LOG(Log::DEBUG, "Applying wlr_output_manager override for {}", monitorName);

    LOG(Log::DEBUG, " > overriding enabled: {} -> {}", !rule.m_disabled, state.enabled);
    rule.m_disabled = !state.enabled;

    if ((state.committedProperties & OUTPUT_HEAD_COMMITTED_MODE) || (state.committedProperties & OUTPUT_HEAD_COMMITTED_CUSTOM_MODE)) {
        LOG(Log::DEBUG, " > overriding mode: {:.0f}x{:.0f}@{:.2f}Hz -> {:.0f}x{:.0f}@{:.2f}Hz", rule.m_resolution.x, rule.m_resolution.y, rule.m_refreshRate,
            state.resolution.x, state.resolution.y, state.refresh / 1000.F);
        rule.m_resolution  = state.resolution;
        rule.m_refreshRate = state.refresh / 1000.F;
        rule.m_drmMode     = {};
    }

    if (state.committedProperties & OUTPUT_HEAD_COMMITTED_POSITION) {
        LOG(Log::DEBUG, " > overriding offset: {:.0f}, {:.0f} -> {:.0f}, {:.0f}", rule.m_offset.x, rule.m_offset.y, state.position.x, state.position.y);
        rule.m_offset = state.position;
    }

    if (state.committedProperties & OUTPUT_HEAD_COMMITTED_TRANSFORM) {
        LOG(Log::DEBUG, " > overriding transform: {} -> {}", sc<uint8_t>(rule.m_transform), sc<uint8_t>(state.transform));
        rule.m_transform = state.transform;
    }

    if (state.committedProperties & OUTPUT_HEAD_COMMITTED_SCALE) {
        LOG(Log::DEBUG, " > overriding scale: {:.2f} -> {:.2f}", rule.m_scale, state.scale);
        rule.m_scale = state.scale;
    }

    if (state.committedProperties & OUTPUT_HEAD_COMMITTED_ADAPTIVE_SYNC) {
        LOG(Log::DEBUG, " > overriding vrr: {} -> {}", rule.m_vrr.value_or(0), state.adaptiveSync);
        rule.m_vrr = sc<int>(state.adaptiveSync);
    }

    return rule;
}

SApplyMonitorRulesResult Monitor::applyResolvedMonitorRules(const std::function<Config::CMonitorRule(const PHLMONITOR&)>& ruleResolver, bool stopOnFailure, bool forceApply) {
    SApplyMonitorRulesResult result;
    if (!State::monitorState())
        return result;

    std::vector<PHLMONITOR> monsForRefresh;

    for (auto const& m : State::monitorState()->allMonitors()) {
        if (!m || !m->m_output || m->m_isUnsafeFallback)
            continue;

        auto rule = ruleResolver(m);

        bool mustApplySoft = false;

        // Check if mirror state differs from rule.
        if (!!m->m_mirrorOf == rule.m_mirrorOf.empty()) {
            if (m->m_mirrorOf)
                mustApplySoft = true;
            else if (std::ranges::any_of(State::monitorState()->monitors(), [&rule](const auto& mon) { return mon->matchesStaticSelector(rule.m_mirrorOf); }))
                mustApplySoft = true;
        }

        const auto cmp = rule.compare(m->m_activeMonitorRule);

        if (!forceApply && !mustApplySoft && cmp == Config::COMPARISON_FULL_MATCH)
            continue;

        m->m_splash = nullptr;

        monsForRefresh.emplace_back(m);

        if (!forceApply && cmp != Config::COMPARISON_NO_MATCH) {
            m->applyMonitorRuleSoft(Config::CMonitorRule{rule});
            continue;
        }

        if (!m->applyMonitorRule(Config::CMonitorRule{rule})) {
            LOG(Log::ERR, "[OutputConfigTransaction] failed to apply rule to {}!", m->m_name);
            result.ok = false;
            if (result.failedMonitor.empty())
                result.failedMonitor = m->m_name;
            if (stopOnFailure) {
                result.refreshedCount = monsForRefresh.size();
                return result;
            }
            continue;
        }
    }

    result.refreshedCount = monsForRefresh.size();
    if (monsForRefresh.empty())
        return result;

    for (const auto& m : monsForRefresh) {
        if (!m->m_output)
            continue;

        if (m->m_enabled == m->m_activeMonitorRule.m_disabled)
            m->m_activeMonitorRule.m_disabled ? m->onDisconnect() : m->onConnect(true);
    }

    if (Desktop::windowState()) {
        for (auto const& w : Desktop::windowState()->windows()) {
            if (w)
                w->updateSurfaceScaleTransformDetails();
        }
    }

    if (State::monitorLayoutController()) {
        State::monitorLayoutController()->arrange();
        State::monitorLayoutController()->checkOverlapsAndNotify();
    }

    return result;
}

COutputConfigTransaction::COutputConfigTransaction(eOutputConfigSource source) : m_source(source) {}

void COutputConfigTransaction::stageRuleSet(std::vector<Config::CMonitorRule> rules) {
    m_hasStagedRuleSet = true;
    m_stagedRuleSet    = std::move(rules);
}

void COutputConfigTransaction::stageMonitorOverride(const std::string& monitorName, Config::CMonitorRule rule) {
    m_monitorOverrides[monitorName] = std::move(rule);
}

void COutputConfigTransaction::stageWlrOverrides(WP<COutputManager> manager, std::unordered_map<std::string, SWlrManagerSavedOutputState> states) {
    m_stagedWlrOverrides.emplace_back(std::move(manager), std::move(states));
}

Config::CMonitorRule COutputConfigTransaction::resolveRuleFor(const PHLMONITOR& monitor) const {
    if (const auto it = m_monitorOverrides.find(monitor->m_name); it != m_monitorOverrides.end())
        return it->second;

    if (m_hasStagedRuleSet) {
        for (const auto& r : m_stagedRuleSet | std::views::reverse) {
            if (!r.m_name.empty() && monitor->matchesStaticSelector(r.m_name))
                return r;
        }
        for (const auto& r : m_stagedRuleSet) {
            if (r.m_name.empty())
                return r;
        }
        return makeDefaultFallbackRule();
    }

    if (Config::monitorRuleMgr())
        return Config::monitorRuleMgr()->get(monitor);

    return monitor->m_activeMonitorRule;
}

bool COutputConfigTransaction::isMonitorTouched(const PHLMONITOR& monitor, const Config::CMonitorRule& resolvedRule) const {
    if (!m_hasStagedRuleSet && !m_monitorOverrides.empty() && !m_monitorOverrides.contains(monitor->m_name))
        return false;

    if (resolvedRule.m_vrr != monitor->m_activeMonitorRule.m_vrr)
        return true;

    auto kmsRule    = resolvedRule;
    kmsRule.m_scale = monitor->m_activeMonitorRule.m_scale;
    return kmsRule.compare(monitor->m_activeMonitorRule) == Config::COMPARISON_NO_MATCH;
}

SOutputConfigResult COutputConfigTransaction::validate() const {
    if (m_source == eOutputConfigSource::PREVIEW && m_hasStagedRuleSet && m_stagedRuleSet.empty() && m_monitorOverrides.empty())
        return {.ok = false, .error = "no monitor rules provided"};

    std::vector<PHLMONITOR> liveMonitors;
    if (State::monitorState()) {
        for (const auto& m : State::monitorState()->allMonitors()) {
            if (m && !m->m_isUnsafeFallback)
                liveMonitors.emplace_back(m);
        }
    }

    std::unordered_map<std::string, std::string> mirrorEdges;

    if (!liveMonitors.empty()) {
        size_t enabledCount = 0;

        for (const auto& m : liveMonitors) {
            const auto rule = resolveRuleFor(m);
            if (const auto r = validateSingleRule(rule, m->m_name); !r.ok)
                return r;

            if (rule.m_disabled)
                continue;

            ++enabledCount;

            if (!rule.m_mirrorOf.empty()) {
                if (m->matchesStaticSelector(rule.m_mirrorOf) || rule.m_mirrorOf == m->m_name)
                    return {.ok = false, .error = std::format("monitor {} cannot mirror itself", m->m_name)};

                std::string targetName = rule.m_mirrorOf;
                for (const auto& other : liveMonitors) {
                    if (other->matchesStaticSelector(rule.m_mirrorOf)) {
                        targetName = other->m_name;
                        break;
                    }
                }
                mirrorEdges[m->m_name] = std::move(targetName);
            }
        }

        // Also validate any staged overrides targeting monitors not currently in liveMonitors.
        for (const auto& [name, rule] : m_monitorOverrides) {
            const bool isLive = std::ranges::any_of(liveMonitors, [&name](const auto& m) { return m->m_name == name; });
            if (isLive)
                continue;

            if (const auto r = validateSingleRule(rule, name); !r.ok)
                return r;

            if (!rule.m_disabled && !rule.m_mirrorOf.empty()) {
                if (!name.empty() && name == rule.m_mirrorOf)
                    return {.ok = false, .error = std::format("monitor {} cannot mirror itself", name)};
                if (!name.empty())
                    mirrorEdges[name] = rule.m_mirrorOf;
            }
        }

        if (enabledCount == 0)
            return {.ok = false, .error = "at least one display must remain enabled"};
    } else {
        std::unordered_map<std::string, Config::CMonitorRule> effectiveRules;
        for (const auto& rule : m_stagedRuleSet)
            effectiveRules[rule.m_name] = rule;
        for (const auto& [name, rule] : m_monitorOverrides)
            effectiveRules[name] = rule;

        size_t enabledCount = 0;
        for (const auto& [name, rule] : effectiveRules) {
            if (const auto r = validateSingleRule(rule, name); !r.ok)
                return r;

            if (rule.m_disabled)
                continue;

            ++enabledCount;

            if (!rule.m_mirrorOf.empty()) {
                if (!name.empty() && name == rule.m_mirrorOf)
                    return {.ok = false, .error = std::format("monitor {} cannot mirror itself", name)};
                if (!name.empty())
                    mirrorEdges[name] = rule.m_mirrorOf;
            }
        }

        if (m_hasStagedRuleSet && !m_stagedRuleSet.empty() && enabledCount == 0)
            return {.ok = false, .error = "at least one display must remain enabled"};
    }

    if (hasMirrorCycle(mirrorEdges))
        return {.ok = false, .error = "mirror cycle detected in output configuration"};

    return {.ok = true, .error = {}};
}

SOutputConfigResult COutputConfigTransaction::testOnly() const {
    if (!State::monitorState())
        return {.ok = true, .error = {}};

    for (const auto& m : State::monitorState()->allMonitors()) {
        if (!m || !m->m_output || m->m_isUnsafeFallback)
            continue;

        const auto rule = resolveRuleFor(m);
        if (!isMonitorTouched(m, rule))
            continue;

        if (!m->testMonitorRule(rule))
            return {.ok = false, .error = std::format("atomic test failed for monitor {}", m->m_name)};
    }

    return {.ok = true, .error = {}};
}

SOutputConfigSnapshot COutputConfigTransaction::captureSnapshot() {
    SOutputConfigSnapshot snap;

    if (Config::monitorRuleMgr())
        snap.managerRules = Config::monitorRuleMgr()->all();

    if (State::monitorState()) {
        for (const auto& m : State::monitorState()->allMonitors()) {
            if (!m || m->m_isUnsafeFallback)
                continue;

            Config::CMonitorRule activeRule = m->m_activeMonitorRule;
            if (activeRule.m_name.empty())
                activeRule.m_name = m->m_name;
            activeRule.m_disabled = !m->m_enabled;

            snap.monitors.push_back(SOutputConfigMonitorSnapshot{
                .name       = m->m_name,
                .activeRule = std::move(activeRule),
                .enabled    = m->m_enabled,
                .position   = m->m_position,
            });
        }
    }

    if (PROTO::outputManagement) {
        snap.wlrOverrides     = PROTO::outputManagement->snapshotOutputStates();
        snap.wlrManagerStates = PROTO::outputManagement->snapshotPerManagerStates();
        snap.hasWlrSnapshot   = true;
    }

    return snap;
}

SOutputConfigResult COutputConfigTransaction::commit(SOutputConfigSnapshot* outSnapshot, bool strictTest) {
    auto snapshot = captureSnapshot();

    if (const auto v = validate(); !v.ok)
        return v;

    if (strictTest) {
        if (const auto t = testOnly(); !t.ok)
            return t;
    }

    if (Config::monitorRuleMgr()) {
        Config::monitorRuleMgr()->cancelScheduledReload();
        if (m_hasStagedRuleSet) {
            Config::monitorRuleMgr()->clear();
            auto& rulesMut = Config::monitorRuleMgr()->allMut();
            for (const auto& rule : m_stagedRuleSet) {
                std::erase_if(rulesMut, [&rule](const auto& e) { return e.m_name == rule.m_name; });
                rulesMut.emplace_back(rule);
            }
        }
    }

    if (m_hasStagedRuleSet && PROTO::outputManagement) {
        const bool hasWildcard = std::ranges::any_of(m_stagedRuleSet, [](const auto& r) { return r.m_name.empty(); });
        for (const auto& mgr : PROTO::outputManagement->managers()) {
            if (!mgr)
                continue;

            if (hasWildcard) {
                mgr->m_monitorStates.clear();
                continue;
            }

            std::erase_if(mgr->m_monitorStates, [this](const auto& entry) {
                const auto& monName = entry.first;
                if (std::ranges::any_of(m_stagedRuleSet, [&monName](const auto& r) { return r.m_name == monName; }))
                    return true;

                if (State::monitorState()) {
                    for (const auto& m : State::monitorState()->allMonitors()) {
                        if (m && m->m_name == monName) {
                            return std::ranges::any_of(m_stagedRuleSet, [&m](const auto& r) { return !r.m_name.empty() && m->matchesStaticSelector(r.m_name); });
                        }
                    }
                }
                return false;
            });
        }
    }

    for (const auto& [mgrWeak, states] : m_stagedWlrOverrides) {
        if (auto mgr = mgrWeak.lock())
            mgr->m_monitorStates = states;
    }

    const auto applyRes = applyResolvedMonitorRules([this](const PHLMONITOR& m) { return resolveRuleFor(m); }, /*stopOnFailure*/ true, /*forceApply*/ false);
    if (!applyRes.ok) {
        const std::string err = std::format("failed to apply monitor rule for {}", applyRes.failedMonitor);
        rollback(snapshot);
        return {.ok = false, .error = err};
    }

    if (Config::monitorRuleMgr())
        Config::monitorRuleMgr()->m_events.stateReloaded.emit();

    if (outSnapshot)
        *outSnapshot = std::move(snapshot);

    return {.ok = true, .error = {}};
}

bool COutputConfigTransaction::rollback(const SOutputConfigSnapshot& snapshot) {
    if (Config::monitorRuleMgr()) {
        Config::monitorRuleMgr()->cancelScheduledReload();
        Config::monitorRuleMgr()->allMut() = snapshot.managerRules;
    }

    if (PROTO::outputManagement) {
        if (snapshot.hasWlrSnapshot)
            PROTO::outputManagement->restorePerManagerStates(snapshot.wlrManagerStates);
        else if (!snapshot.wlrManagerStates.empty())
            PROTO::outputManagement->restorePerManagerStates(snapshot.wlrManagerStates);
        else if (snapshot.wlrOverrides.has_value())
            PROTO::outputManagement->restoreOutputStates(*snapshot.wlrOverrides);
    }

    std::unordered_map<std::string, SOutputConfigMonitorSnapshot> snapByName;
    snapByName.reserve(snapshot.monitors.size());
    for (const auto& entry : snapshot.monitors)
        snapByName[entry.name] = entry;

    const auto applyRes = applyResolvedMonitorRules(
        [&snapByName](const PHLMONITOR& m) -> Config::CMonitorRule {
            if (const auto it = snapByName.find(m->m_name); it != snapByName.end()) {
                Config::CMonitorRule restored = it->second.activeRule;
                restored.m_disabled           = !it->second.enabled;
                return restored;
            }
            if (Config::monitorRuleMgr())
                return Config::monitorRuleMgr()->get(m);
            return m->m_activeMonitorRule;
        },
        /*stopOnFailure*/ false, /*forceApply*/ true);

    if (Config::monitorRuleMgr())
        Config::monitorRuleMgr()->m_events.stateReloaded.emit();

    return applyRes.ok;
}
