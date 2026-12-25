#include "OutputPreviewManager.hpp"

#include "Monitor.hpp"
#include "../config/shared/monitor/MonitorRuleManager.hpp"
#include "../config/shared/monitor/Parser.hpp"
#include "../debug/log/Logger.hpp"
#include "../event/EventBus.hpp"
#include "../eventLoop/EventLoopManager.hpp"
#include "../eventLoop/EventLoopTimer.hpp"
#include "../ipc/s2/S2.hpp"
#include "../state/MonitorState.hpp"

#include <glaze/glaze.hpp>
#include <hyprutils/string/String.hpp>
#include <hyprutils/utils/ScopeGuard.hpp>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <ranges>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

using namespace Monitor;

UP<COutputPreviewManager>& Monitor::outputPreviewMgr() {
    static UP<COutputPreviewManager> p;
    return p;
}

COutputPreviewManager* Monitor::ensureOutputPreviewMgr() {
    auto& p = outputPreviewMgr();
    if (!p)
        p = makeUnique<COutputPreviewManager>();
    return p.get();
}

namespace {
    void emitPreviewEvent(uint64_t id, std::string_view state, int64_t timeoutMs = -1) {
        if (!IPC::Socket2::sock())
            return;
        if (timeoutMs >= 0)
            IPC::Socket2::sock()->postEvent({"outputpreview", std::format("{},{},{}", id, state, timeoutMs)});
        else
            IPC::Socket2::sock()->postEvent({"outputpreview", std::format("{},{}", id, state)});
    }

    bool isInternalConnector(std::string_view name) {
        return name.starts_with("eDP") || name.starts_with("LVDS") || name.starts_with("DSI");
    }

    std::string resolveDisplaysStatePath() {
        if (const char* xdg = std::getenv("XDG_STATE_HOME"); xdg && *xdg)
            return std::string(xdg) + "/lerp/displays.json";
        if (const char* home = std::getenv("HOME"); home && *home)
            return std::string(home) + "/.local/state/lerp/displays.json";
        return {};
    }

    // Compositor-authoritative symlink-safe atomic persistence of $XDG_STATE_HOME/lerp/displays.json.
    // Writes the exact live confirmed monitor state (preserving all other saved topologies).
    // Returns false (without clobbering existing data) if validation, serialization, or atomic I/O fails.
    bool persistConfirmedDisplays(std::string* errOut = nullptr) {
        if (!State::monitorState()) {
            if (errOut)
                *errOut = "monitor state unavailable";
            return false;
        }
        const std::string path = resolveDisplaysStatePath();
        if (path.empty()) {
            if (errOut)
                *errOut = "cannot resolve displays.json path";
            return false;
        }

        // Count m_shortDescription occurrences so duplicate identical monitors fall back to connector name.
        std::unordered_map<std::string, size_t> descCounts;
        for (const auto& m : State::monitorState()->allMonitors()) {
            if (!m || m->m_isUnsafeFallback)
                continue;
            const std::string shortDesc = Hyprutils::String::trim(m->m_shortDescription);
            if (!shortDesc.empty())
                ++descCounts[shortDesc];
        }

        glz::generic::array_t    outputs;
        std::vector<std::string> topoIds;
        for (const auto& m : State::monitorState()->allMonitors()) {
            if (!m || m->m_isUnsafeFallback)
                continue;
            // Use m_shortDescription (matches LuaMonitor `m.description` and `j/monitors`).
            const std::string shortDesc = Hyprutils::String::trim(m->m_shortDescription);
            const std::string sel =
                (!shortDesc.empty() && descCounts[shortDesc] == 1) ? ("desc:" + shortDesc) : m->m_name;
            if (sel.empty())
                continue;
            topoIds.push_back(sel);

            glz::generic::object_t o;
            o["selector"]  = sel;
            o["connector"] = m->m_name;
            o["disabled"]  = !m->m_enabled;
            o["mode"]      = std::format("{}x{}@{:.2f}", static_cast<int>(m->m_pixelSize.x), static_cast<int>(m->m_pixelSize.y), m->m_refreshRate);
            o["position"]  = std::format("{}x{}", static_cast<int>(m->m_position.x), static_cast<int>(m->m_position.y));
            o["scale"]     = static_cast<double>(m->m_scale);
            o["transform"] = static_cast<double>(static_cast<int>(m->m_transform));
            if (m->m_activeMonitorRule.m_vrr.has_value())
                o["vrr"] = static_cast<double>(*m->m_activeMonitorRule.m_vrr);
            o["bitdepth"] = static_cast<double>((m->m_enabled10bit || m->m_activeMonitorRule.m_enable10bit) ? 10 : 8);
            if (!m->m_activeMonitorRule.m_mirrorOf.empty())
                o["mirror"] = m->m_activeMonitorRule.m_mirrorOf;
            else if (auto mir = m->m_mirrorOf.lock())
                o["mirror"] = mir->m_name;
            outputs.emplace_back(std::move(o));
        }
        if (outputs.empty()) {
            if (errOut)
                *errOut = "no persistable monitors";
            return false;
        }

        std::ranges::sort(topoIds);
        std::string topoKey;
        for (size_t i = 0; i < topoIds.size(); ++i) {
            if (i > 0)
                topoKey += '|';
            topoKey += topoIds[i];
        }

        constexpr size_t kMaxDisplaysBytes = 1024 * 1024;
        glz::generic     root              = glz::generic::object_t{};
        {
            const int inFd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            if (inFd >= 0) {
                struct stat st{};
                if (::fstat(inFd, &st) != 0 || !S_ISREG(st.st_mode) || static_cast<size_t>(st.st_size) > kMaxDisplaysBytes) {
                    ::close(inFd);
                    if (errOut)
                        *errOut = "existing displays.json is not a valid bounded regular file";
                    return false;
                }
                std::string existing;
                existing.reserve(static_cast<size_t>(st.st_size));
                char buf[8192];
                while (true) {
                    const ssize_t n = ::read(inFd, buf, sizeof(buf));
                    if (n < 0) {
                        if (errno == EINTR)
                            continue;
                        ::close(inFd);
                        if (errOut)
                            *errOut = "failed reading existing displays.json";
                        return false;
                    }
                    if (n == 0)
                        break;
                    if (existing.size() + static_cast<size_t>(n) > kMaxDisplaysBytes) {
                        ::close(inFd);
                        if (errOut)
                            *errOut = "existing displays.json exceeds 1 MiB limit";
                        return false;
                    }
                    existing.append(buf, static_cast<size_t>(n));
                }
                ::close(inFd);
                glz::generic parsed;
                if (glz::read_json(parsed, existing) || !parsed.is_object()) {
                    if (errOut)
                        *errOut = "refusing to overwrite malformed displays.json";
                    return false;
                }
                const auto& parsedObj = parsed.get_object();
                if (parsedObj.contains("_version")) {
                    const auto& ver = parsedObj.at("_version");
                    if (!ver.is_number() || ver.get_number() != 1.0) {
                        if (errOut)
                            *errOut = "refusing to overwrite displays.json with invalid or unsupported _version";
                        return false;
                    }
                }
                if (parsedObj.contains("topologies") && !parsedObj.at("topologies").is_object()) {
                    if (errOut)
                        *errOut = "refusing to overwrite displays.json with non-object topologies";
                    return false;
                }
                root = std::move(parsed);
            } else if (errno != ENOENT) {
                if (errOut)
                    *errOut = std::string("refusing unsafe displays.json: ") + std::strerror(errno);
                return false;
            }
        }
        auto& rootObj       = root.get_object();
        rootObj["_version"] = 1.0;

        glz::generic::object_t topoObj;
        topoObj["topologyKey"] = topoKey;
        topoObj["outputs"]     = std::move(outputs);

        if (!rootObj.contains("topologies") || !rootObj["topologies"].is_object())
            rootObj["topologies"] = glz::generic::object_t{};
        rootObj["topologies"].get_object()[topoKey] = topoObj;
        rootObj["active"]                           = std::move(topoObj);

        std::string outJson;
        if (const auto ec = glz::write<glz::opts{.prettify = true}>(root, outJson); ec) {
            LOG(Log::ERR, "[OutputPreviewManager] failed to serialize displays.json");
            if (errOut)
                *errOut = "failed to serialize displays.json";
            return false;
        }
        outJson.push_back('\n');
        if (outJson.size() > kMaxDisplaysBytes) {
            if (errOut)
                *errOut = "serialized displays.json exceeds 1 MiB limit";
            return false;
        }

        std::error_code fsec;
        const auto      fsPath   = std::filesystem::path(path);
        const auto      parent   = fsPath.parent_path();
        const auto      baseName = fsPath.filename().string();
        std::filesystem::create_directories(parent, fsec);

        const int dirFd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (dirFd < 0) {
            if (errOut)
                *errOut = "cannot open displays.json directory safely";
            return false;
        }

        struct stat targetSt{};
        if (::fstatat(dirFd, baseName.c_str(), &targetSt, AT_SYMLINK_NOFOLLOW) == 0 && !S_ISREG(targetSt.st_mode)) {
            ::close(dirFd);
            if (errOut)
                *errOut = "refusing to replace symlink/non-regular displays.json";
            return false;
        }

        int         fd = -1;
        std::string tmpName;
        for (int attempt = 0; attempt < 16; ++attempt) {
            const auto rnd = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count())
                ^ (static_cast<uint64_t>(::getpid()) << 32) ^ static_cast<uint64_t>(attempt * 0x9e3779b9ULL);
            tmpName = std::format(".{}.tmp.{:x}", baseName, rnd);
            fd      = ::openat(dirFd, tmpName.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0644);
            if (fd >= 0)
                break;
            if (errno != EEXIST)
                break;
        }
        if (fd < 0) {
            ::close(dirFd);
            if (errOut)
                *errOut = "cannot create temporary displays.json file";
            return false;
        }

        size_t written = 0;
        bool   ok      = (::fchmod(fd, 0644) == 0);
        while (ok && written < outJson.size()) {
            const ssize_t n = ::write(fd, outJson.data() + written, outJson.size() - written);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                ok = false;
                break;
            }
            written += static_cast<size_t>(n);
        }
        if (ok && ::fsync(fd) != 0)
            ok = false;
        if (::close(fd) != 0)
            ok = false;
        if (!ok || ::renameat(dirFd, tmpName.c_str(), dirFd, baseName.c_str()) != 0) {
            ::unlinkat(dirFd, tmpName.c_str(), 0);
            ::close(dirFd);
            LOG(Log::ERR, "[OutputPreviewManager] failed to persist {}", path);
            if (errOut)
                *errOut = "atomic rename failed for displays.json";
            return false;
        }
        (void)::fsync(dirFd);
        ::close(dirFd);
        return true;
    }

    void ensureAtLeastOneOutputEnabled() {
        if (!State::monitorState() || !Config::monitorRuleMgr())
            return;

        PHLMONITOR firstInternal;
        PHLMONITOR firstAny;
        bool       anyEnabled = false;
        for (const auto& m : State::monitorState()->allMonitors()) {
            if (!m || m->m_isUnsafeFallback)
                continue;
            if (m->m_enabled && m->m_dpmsStatus) {
                anyEnabled = true;
                break;
            }
            if (!firstAny)
                firstAny = m;
            if (!firstInternal && isInternalConnector(m->m_name))
                firstInternal = m;
        }
        if (anyEnabled)
            return;

        const auto rescue = firstInternal ? firstInternal : firstAny;
        if (!rescue)
            return;

        LOG(Log::WARN, "[OutputPreviewManager] zero active lit monitors after topology change; rescuing '{}'", rescue->m_name);
        Config::CMonitorRule rule;
        rule.m_name     = rescue->m_name;
        rule.m_disabled = false;
        rule.m_scale    = -1.F;
        rule.m_offset   = {-INT32_MAX, -INT32_MAX};
        Config::monitorRuleMgr()->add(std::move(rule));
        Config::monitorRuleMgr()->ensureMonitorStatus();
        rescue->setDPMS(true);
        if (!rescue->m_enabled || !rescue->m_dpmsStatus) {
            LOG(Log::ERR, "[OutputPreviewManager] rescue of '{}' did not produce an active lit output (enabled={}, dpms={})",
                rescue->m_name, rescue->m_enabled, rescue->m_dpmsStatus);
        }
    }

    std::string trimView(std::string_view sv) {
        return Hyprutils::String::trim(std::string{sv});
    }

    std::string toLowerCopy(std::string_view sv) {
        std::string out(sv);
        std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return out;
    }

    std::vector<std::string> splitPreservingEmpty(std::string_view sv, char delim) {
        std::vector<std::string> out;
        size_t                   start = 0;
        while (start <= sv.size()) {
            const size_t pos = sv.find(delim, start);
            if (pos == std::string_view::npos) {
                out.emplace_back(trimView(sv.substr(start)));
                break;
            }
            out.emplace_back(trimView(sv.substr(start, pos - start)));
            start = pos + 1;
        }
        return out;
    }

    std::expected<void, std::string> applyMonitorRuleOption(Config::CMonitorRuleParser& parser, const std::string& rawKey, const std::string& value) {
        const auto key = toLowerCopy(rawKey);

        if (key == "mode") {
            if (!parser.parseMode(value))
                return std::unexpected(std::format("invalid mode '{}'", value));
            return {};
        }
        if (key == "position" || key == "pos") {
            if (!parser.parsePosition(value))
                return std::unexpected(std::format("invalid position '{}'", value));
            return {};
        }
        if (key == "scale") {
            if (!parser.parseScale(value))
                return std::unexpected(std::format("invalid scale '{}'", value));
            return {};
        }
        if (key == "disabled" || key == "disable") {
            const auto v = toLowerCopy(value);
            if (v.empty() || v == "1" || v == "true" || v == "yes") {
                parser.setDisabled();
                return {};
            }
            if (v == "0" || v == "false" || v == "no") {
                parser.rule().m_disabled = false;
                return {};
            }
            return std::unexpected(std::format("invalid disabled value '{}'", value));
        }
        if (key == "transform") {
            if (!parser.parseTransform(value))
                return std::unexpected(std::format("invalid transform '{}'", value));
            return {};
        }
        if (key == "mirror") {
            parser.setMirror(value);
            return {};
        }
        if (key == "bitdepth") {
            if (!parser.parseBitdepth(value))
                return std::unexpected(std::format("invalid bitdepth '{}'", value));
            return {};
        }
        if (key == "cm") {
            if (!parser.parseCM(value))
                return std::unexpected(std::format("invalid cm '{}'", value));
            return {};
        }
        if (key == "sdrbrightness") {
            if (!parser.parseSDRBrightness(value))
                return std::unexpected(std::format("invalid sdrbrightness '{}'", value));
            return {};
        }
        if (key == "sdrsaturation") {
            if (!parser.parseSDRSaturation(value))
                return std::unexpected(std::format("invalid sdrsaturation '{}'", value));
            return {};
        }
        if (key == "vrr") {
            if (!parser.parseVRR(value))
                return std::unexpected(std::format("invalid vrr '{}'", value));
            return {};
        }
        if (key == "icc") {
            if (!parser.parseICC(value))
                return std::unexpected(std::format("invalid icc '{}'", value));
            return {};
        }

        return std::unexpected(std::format("unknown monitor rule option '{}'", rawKey));
    }

    bool isKeyValueFirstToken(std::string_view token) {
        const auto eq = token.find('=');
        if (eq == std::string_view::npos)
            return false;

        const auto key = toLowerCopy(trimView(token.substr(0, eq)));
        return key == "output" || key == "name" || key == "mode" || key == "position" || key == "pos" || key == "scale" || key == "disabled" || key == "disable";
    }
}

std::expected<Config::CMonitorRule, std::string> Monitor::parseMonitorRuleSpec(std::string_view spec) {
    const auto trimmed = trimView(spec);
    if (trimmed.empty())
        return std::unexpected("empty monitor rule");

    const auto tokens = splitPreservingEmpty(trimmed, ',');
    if (tokens.empty())
        return std::unexpected("empty monitor rule");

    if (isKeyValueFirstToken(tokens[0])) {
        std::string outputName;
        for (const auto& tok : tokens) {
            if (tok.empty())
                continue;
            const auto eq = tok.find('=');
            if (eq == std::string::npos)
                return std::unexpected(std::format("expected key=value pair, got '{}'", tok));
            const auto key = toLowerCopy(trimView(tok.substr(0, eq)));
            if (key == "output" || key == "name")
                outputName = trimView(tok.substr(eq + 1));
        }

        Config::CMonitorRuleParser parser(outputName);
        for (const auto& tok : tokens) {
            if (tok.empty())
                continue;
            const auto eq  = tok.find('=');
            const auto key = toLowerCopy(trimView(tok.substr(0, eq)));
            const auto val = trimView(tok.substr(eq + 1));
            if (key == "output" || key == "name")
                continue;
            if (const auto res = applyMonitorRuleOption(parser, key, val); !res)
                return std::unexpected(res.error());
        }

        if (const auto err = parser.getError(); err.has_value())
            return std::unexpected(*err);
        return parser.rule();
    }

    if (tokens.size() < 2)
        return std::unexpected("monitor rule requires at least output name and mode");

    Config::CMonitorRuleParser parser(tokens[0]);

    const auto                 secondLower = toLowerCopy(tokens[1]);
    if (secondLower == "disable" || secondLower == "disabled") {
        parser.setDisabled();
        return parser.rule();
    }

    if (!parser.parseMode(tokens[1]))
        return std::unexpected(std::format("invalid mode '{}'", tokens[1]));

    if (tokens.size() >= 3 && !tokens[2].empty() && !parser.parsePosition(tokens[2]))
        return std::unexpected(std::format("invalid position '{}'", tokens[2]));

    if (tokens.size() >= 4 && !tokens[3].empty() && !parser.parseScale(tokens[3]))
        return std::unexpected(std::format("invalid scale '{}'", tokens[3]));

    for (size_t i = 4; i < tokens.size();) {
        if (tokens[i].empty()) {
            ++i;
            continue;
        }

        const auto lower = toLowerCopy(tokens[i]);
        if (lower == "disable" || lower == "disabled") {
            parser.setDisabled();
            ++i;
            continue;
        }

        if (const auto eq = tokens[i].find('='); eq != std::string::npos) {
            const auto key = trimView(tokens[i].substr(0, eq));
            const auto val = trimView(tokens[i].substr(eq + 1));
            if (const auto res = applyMonitorRuleOption(parser, key, val); !res)
                return std::unexpected(res.error());
            ++i;
            continue;
        }

        if (i + 1 >= tokens.size())
            return std::unexpected(std::format("missing value for option '{}'", tokens[i]));

        if (const auto res = applyMonitorRuleOption(parser, tokens[i], tokens[i + 1]); !res)
            return std::unexpected(res.error());
        i += 2;
    }

    if (const auto err = parser.getError(); err.has_value())
        return std::unexpected(*err);

    return parser.rule();
}

std::expected<std::vector<Config::CMonitorRule>, std::string> Monitor::parseMonitorRuleList(std::string_view specs) {
    const auto trimmed = trimView(specs);
    if (trimmed.empty())
        return std::unexpected("no monitor rules provided");

    std::vector<Config::CMonitorRule> rules;
    size_t                            start = 0;
    while (start <= trimmed.size()) {
        const size_t pos = trimmed.find(';', start);
        const auto   seg = pos == std::string::npos ? std::string_view{trimmed}.substr(start) : std::string_view{trimmed}.substr(start, pos - start);
        const auto   one = trimView(seg);
        if (!one.empty()) {
            auto parsed = parseMonitorRuleSpec(one);
            if (!parsed)
                return std::unexpected(parsed.error());
            rules.emplace_back(std::move(*parsed));
        }

        if (pos == std::string::npos)
            break;
        start = pos + 1;
    }

    if (rules.empty())
        return std::unexpected("no monitor rules provided");

    return rules;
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

    // Never run zero-output rescue on newMon because MonitorState emits newMon
    // BEFORE onConnect() evaluates the user's configured monitor rules (m_enabled is
    // still false). Only run rescue on monitor removal (destroyMon) or failed rollback.
    m_listeners.newMon     = Event::bus()->m_events.monitor.newMon.listen([this](PHLMONITOR) { onMonitorTopologyChanged(/*allowRescue=*/false); });
    m_listeners.destroyMon = Event::bus()->m_events.monitor.destroyMon.listen([this](PHLMONITOR) { onMonitorTopologyChanged(/*allowRescue=*/true); });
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
    if (m_pending || m_applying)
        return {.ok = false, .id = 0, .error = "an output preview is already active"};

    if (timeout.count() <= 0)
        return {.ok = false, .id = 0, .error = "preview timeout must be positive"};

    if (timeout > MAX_PREVIEW_TIMEOUT)
        timeout = MAX_PREVIEW_TIMEOUT;

    if (!m_applyFn) {
        if (!Config::monitorRuleMgr())
            return {.ok = false, .id = 0, .error = "monitor rule manager unavailable"};

        if (State::monitorState()) {
            std::vector<PHLMONITOR> liveMonitors;
            for (const auto& m : State::monitorState()->allMonitors()) {
                if (m && !m->m_isUnsafeFallback)
                    liveMonitors.emplace_back(m);
            }

            if (!liveMonitors.empty()) {
                size_t visibleCount = 0;
                for (const auto& m : liveMonitors) {
                    const Config::CMonitorRule* matched = nullptr;
                    for (const auto& rule : candidateRules | std::views::reverse) {
                        if (!rule.m_name.empty() && m->matchesStaticSelector(rule.m_name)) {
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

                    const bool willBeEnabled = matched ? !matched->m_disabled : m->m_enabled;
                    const bool dpmsReady     = !m->m_enabled || m->m_dpmsStatus;
                    if (willBeEnabled && dpmsReady)
                        ++visibleCount;
                }

                if (visibleCount == 0)
                    return {.ok = false, .id = 0, .error = "at least one display must remain enabled"};
            }
        }

        m_applying = true;
        const Hyprutils::Utils::CScopeGuard applyingGuard([this] { m_applying = false; });

        COutputConfigTransaction            tx(eOutputConfigSource::PREVIEW);
        tx.stageRuleSet(candidateRules);

        SOutputConfigSnapshot snapshot;
        const auto            txRes = tx.commit(&snapshot, /*strictTest*/ true);
        if (!txRes.ok)
            return {.ok = false, .id = 0, .error = txRes.error.empty() ? "failed to apply output preview" : txRes.error};

        if (State::monitorState()) {
            bool hasLive    = false;
            bool anyVisible = false;
            for (const auto& m : State::monitorState()->allMonitors()) {
                if (!m || m->m_isUnsafeFallback)
                    continue;
                hasLive = true;
                if (m->m_enabled && m->m_dpmsStatus)
                    anyVisible = true;
            }
            if (hasLive && !anyVisible) {
                COutputConfigTransaction::rollback(snapshot);
                return {.ok = false, .id = 0, .error = "at least one display must remain enabled"};
            }
        }

        std::vector<SOutputPreviewSnapshot> previewSnapshots;
        previewSnapshots.reserve(snapshot.monitors.size());
        for (const auto& mon : snapshot.monitors) {
            previewSnapshots.push_back(SOutputPreviewSnapshot{
                .monitorName = mon.name,
                .rule        = mon.activeRule,
                .enabled     = mon.enabled,
                .position    = mon.position,
            });
        }
        if (previewSnapshots.empty()) {
            previewSnapshots.reserve(snapshot.managerRules.size());
            for (const auto& rule : snapshot.managerRules) {
                previewSnapshots.push_back(SOutputPreviewSnapshot{
                    .monitorName = rule.m_name,
                    .rule        = rule,
                    .enabled     = !rule.m_disabled,
                    .position    = rule.m_offset,
                });
            }
        }

        const uint64_t id      = ++m_nextId;
        auto           pending = makeUnique<SPendingPreview>();
        pending->id              = id;
        pending->deadline        = now() + timeout;
        pending->snapshots       = std::move(previewSnapshots);
        pending->rollbackRules   = snapshot.managerRules;
        pending->snapshot        = std::move(snapshot);
        pending->usedTransaction = true;
        pending->timer           = makeShared<EventLoop::CEventLoopTimer>(
            timeout, [this, id](SP<EventLoop::CEventLoopTimer>, void*) { onTimeout(id); }, nullptr);

        if (EventLoop::mgr())
            EventLoop::mgr()->addTimer(pending->timer);

        m_pending = std::move(pending);
        emitPreviewEvent(id, "started", timeout.count());
        return {.ok = true, .id = id, .error = {}};
    }

    const auto snapshots = captureSnapshots();
    if (!validateCandidateRules(snapshots, candidateRules))
        return {.ok = false, .id = 0, .error = "at least one display must remain enabled"};

    auto rollbackRules = buildRollbackRules(snapshots);

    if (!applyRules(candidateRules)) {
        if (!rollbackRules.empty())
            applyRules(rollbackRules);
        return {.ok = false, .id = 0, .error = "failed to apply output preview"};
    }

    const uint64_t id      = ++m_nextId;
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
    emitPreviewEvent(id, "started", timeout.count());
    return {.ok = true, .id = id, .error = {}};
}

bool COutputPreviewManager::confirmPreview(uint64_t id, std::string* errOut) {
    if (!m_pending || m_pending->id != id) {
        if (errOut)
            *errOut = "unknown or expired preview id";
        return false;
    }

    if (now() >= m_pending->deadline) {
        handleTimeoutRollback(id);
        if (errOut)
            *errOut = "preview expired";
        return false;
    }

    if (!m_applyFn) {
        std::string persistErr;
        if (!persistConfirmedDisplays(&persistErr)) {
            LOG(Log::ERR, "[OutputPreviewManager] confirmPreview({}) failed to persist displays.json: {}", id, persistErr);
            emitPreviewEvent(id, "confirm_persist_failed");
            if (errOut)
                *errOut = persistErr.empty() ? "failed to persist confirmed displays" : persistErr;
            return false;
        }
    }
    clearPending();
    emitPreviewEvent(id, "confirmed");
    return true;
}

bool COutputPreviewManager::cancelPreview(uint64_t id) {
    if (!m_pending || m_pending->id != id)
        return false;

    const bool ok = rollbackActive();
    if (!ok && !m_applyFn)
        ensureAtLeastOneOutputEnabled();
    emitPreviewEvent(id, ok ? "cancelled" : "cancel_rollback_failed");
    return ok;
}

bool COutputPreviewManager::cancelActivePreview() {
    return m_pending ? cancelPreview(m_pending->id) : false;
}

void COutputPreviewManager::onMonitorTopologyChanged(bool allowRescue) {
    if (m_applying)
        return;

    if (m_pending) {
        const uint64_t id = m_pending->id;
        LOG(Log::DEBUG, "[OutputPreviewManager] rolling back active preview {} due to monitor topology change", id);
        const bool ok = rollbackActive();
        emitPreviewEvent(id, ok ? "topology_rolled_back" : "topology_rollback_failed");
        if (!ok && !m_applyFn)
            ensureAtLeastOneOutputEnabled();
    }

    if (allowRescue && !m_applyFn)
        ensureAtLeastOneOutputEnabled();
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

int64_t COutputPreviewManager::remainingMs() const {
    if (!m_pending)
        return 0;

    const auto current = now();
    if (current >= m_pending->deadline)
        return 0;

    return std::chrono::duration_cast<std::chrono::milliseconds>(m_pending->deadline - current).count();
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

    bool restored = false;
    if (pending->usedTransaction) {
        m_applying = true;
        const Hyprutils::Utils::CScopeGuard applyingGuard([this] { m_applying = false; });
        restored = COutputConfigTransaction::rollback(pending->snapshot);
    } else {
        restored = applyRules(pending->rollbackRules);
    }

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

void COutputPreviewManager::handleTimeoutRollback(uint64_t id) {
    const bool ok = rollbackActive();
    if (!ok && !m_applyFn)
        ensureAtLeastOneOutputEnabled();
    emitPreviewEvent(id, ok ? "timeout" : "timeout_rollback_failed");
}

void COutputPreviewManager::onTimeout(uint64_t id) {
    if (!m_pending || m_pending->id != id)
        return;

    LOG(Log::DEBUG, "[OutputPreviewManager] preview {} timed out, rolling back display configuration", id);
    handleTimeoutRollback(id);
}
