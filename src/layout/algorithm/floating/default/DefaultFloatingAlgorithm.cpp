#include "DefaultFloatingAlgorithm.hpp"

#include "../../Algorithm.hpp"

#include "../../../target/WindowTarget.hpp"
#include "../../../space/Space.hpp"

#include "../../../../animation/AnimationManager.hpp"
#include "../../../../config/ConfigValue.hpp"
#include "../../../../config/shared/animation/AnimationTree.hpp"
#include "../../../../Compositor.hpp"
#include "../../../../desktop/rule/windowRule/WindowRuleApplicator.hpp"
#include "../../../../desktop/state/WindowState.hpp"
#include "../../../../desktop/view/window/Window.hpp"
#include "../../../../event/EventBus.hpp"
#include "../../../../ipc/s2/S2.hpp"
#include "../../../../managers/eventLoop/EventLoopManager.hpp"
#include "../../../../managers/eventLoop/EventLoopTimer.hpp"
#include "../../../../managers/fullscreen/FullscreenController.hpp"
#include "../../../../managers/fullscreen/handler/FullscreenHandler.hpp"
#include "../../../../output/Monitor.hpp"
#include "../../../../protocols/SessionManagement.hpp"
#include "../../../../render/Renderer.hpp"
#include "../../../../state/MonitorState.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include <vector>

using namespace Layout;
using namespace Layout::Floating;
namespace fs = std::filesystem;

static bool boxMatchesWithin(const CBox& a, const CBox& b, double tol) {
    return std::abs(a.x - b.x) < tol && std::abs(a.y - b.y) < tol && std::abs(a.w - b.w) < tol && std::abs(a.h - b.h) < tol;
}

static bool isValidRememberedSize(const Vector2D& size) {
    return std::isfinite(size.x) && std::isfinite(size.y) && size.x >= 1.0 && size.y >= 1.0;
}

static bool isEligibleForAutoFloating(const PHLWINDOW& window) {
    if (window->metadata().initialAppID().empty())
        return false;

    if (window->suggestsFloat() || window->backend().parent())
        return false;

    const auto TRAITS = window->backend().traits();
    if (TRAITS.overrideRedirect || TRAITS.fullscreen)
        return false;

    const auto& STATIC = window->m_ruleApplicator->static_;
    return !STATIC.size && !STATIC.position && !STATIC.center.value_or(false) && !STATIC.fullscreen.value_or(false) && !STATIC.maximize.value_or(false) &&
        STATIC.fullscreenStateInternal.value_or(0) == 0;
}

static bool reachableIn(const CBox& b, const CBox& a, double kx, double ky) {
    return b.x + b.w >= a.x + kx && b.x <= a.x + a.w - kx && b.y >= a.y && b.y <= a.y + a.h - ky;
}

static SBoxExtents reservedExtents(const SP<ITarget>& target) {
    return (target && target->window()) ? target->window()->getFullWindowReservedArea() : SBoxExtents{};
}

static CBox insetForReserved(const CBox& outer, const SBoxExtents& reserved) {
    return CBox{
        outer.x + reserved.topLeft.x,
        outer.y + reserved.topLeft.y,
        std::max(1.0, outer.w - (reserved.topLeft.x + reserved.bottomRight.x)),
        std::max(1.0, outer.h - (reserved.topLeft.y + reserved.bottomRight.y)),
    }
        .round();
}

static bool fitsSizeHints(const SP<ITarget>& target, const CBox& clientBox) {
    const auto MIN_HINT = target->minSize();
    const auto MAX_HINT = target->maxSize();
    if (MIN_HINT && (clientBox.w < MIN_HINT->x - 1 || clientBox.h < MIN_HINT->y - 1))
        return false;
    if (MAX_HINT && (clientBox.w > MAX_HINT->x + 1 || clientBox.h > MAX_HINT->y + 1))
        return false;
    return true;
}

static CBox relativeToArea(const CBox& outer, const CBox& area) {
    if (area.w <= 0.0 || area.h <= 0.0)
        return {};
    return {
        (outer.x - area.x) / area.w,
        (outer.y - area.y) / area.h,
        outer.w / area.w,
        outer.h / area.h,
    };
}

static void postWindowGeom(const SP<ITarget>& target) {
    if (IPC::Socket2::sock() && target && target->window())
        IPC::Socket2::sock()->postEvent({"windowgeom", std::format("{:x}", rc<uintptr_t>(target->window().get()))});
}

static std::optional<fs::path> sizeFile(const std::string& app) {
    if (app.empty() || app.size() > 100)
        return std::nullopt;

    const auto XDG_STATE_HOME = std::getenv("XDG_STATE_HOME");
    const auto HOME           = std::getenv("HOME");

    fs::path   root;
    if (XDG_STATE_HOME && fs::path(XDG_STATE_HOME).is_absolute())
        root = XDG_STATE_HOME;
    else if (HOME && fs::path(HOME).is_absolute())
        root = fs::path(HOME) / ".local" / "state";
    else
        return std::nullopt;

    std::string name;
    name.reserve(app.size() * 2);
    for (const unsigned char c : app)
        name += std::format("{:02x}", c);

    return root / "hyprlerp" / "floating-sizes" / name;
}

constexpr const Vector2D DEFAULT_SIZE              = {640, 400};
constexpr double         KEEP_ON_SCREEN_X          = 48.0;
constexpr double         KEEP_ON_SCREEN_Y          = 32.0;
constexpr double         CASCADE_STEP              = 32.0;
constexpr int            REMEMBER_DEBOUNCE_MS      = 1000;
constexpr double         EDGE_TILE_MATCH_TOLERANCE = 3.0;
constexpr double         EDGE_TILE_CORNER_MULT     = 6.0;
constexpr double         MIN_FLOATING_DIM          = 5.0;
constexpr double         SPLIT_SEAM_TOLERANCE      = 6.0;
constexpr double         SPLIT_MIN_SPAN_OVERLAP    = 4.0;
constexpr double         SPLIT_MIN_CLIENT_SIZE     = 100.0;
constexpr double         SPLIT_BORDER_EDGE_SLOP    = 16.0;
constexpr double         SPLIT_SEAM_GRAB_SLOP      = 24.0;

static uint8_t tiledEdgesForBox(const CBox& outer, const CBox& area) {
    uint8_t edges = Desktop::View::TILED_EDGE_NONE;
    if (std::abs(outer.x - area.x) <= SPLIT_SEAM_TOLERANCE)
        edges |= Desktop::View::TILED_EDGE_LEFT;
    if (std::abs((outer.x + outer.w) - (area.x + area.w)) <= SPLIT_SEAM_TOLERANCE)
        edges |= Desktop::View::TILED_EDGE_RIGHT;
    if (std::abs(outer.y - area.y) <= SPLIT_SEAM_TOLERANCE)
        edges |= Desktop::View::TILED_EDGE_TOP;
    if (std::abs((outer.y + outer.h) - (area.y + area.h)) <= SPLIT_SEAM_TOLERANCE)
        edges |= Desktop::View::TILED_EDGE_BOTTOM;
    return edges;
}

struct SRememberedSizeStore {
    std::optional<Vector2D> read(const std::string& app) const {
        if (const auto IT = pending.find(app); IT != pending.end())
            return IT->second;

        const auto PATH = sizeFile(app);
        if (!PATH)
            return std::nullopt;

        double        w = 0.0;
        double        h = 0.0;
        std::ifstream in(*PATH);
        if (!(in >> w >> h) || !isValidRememberedSize({w, h}))
            return std::nullopt;

        return Vector2D{w, h};
    }

    void record(const std::string& app, const Vector2D& size) {
        if (!isValidRememberedSize(size) || !sizeFile(app))
            return;

        pending[app] = size;

        if (!g_pEventLoopManager) {
            flush();
            return;
        }

        if (!flushTimer || timerManager != g_pEventLoopManager.get()) {
            timerManager = g_pEventLoopManager.get();
            flushTimer   = makeShared<CEventLoopTimer>(std::nullopt, [this](SP<CEventLoopTimer>, void*) { flush(); }, nullptr);
            g_pEventLoopManager->addTimer(flushTimer);
        }

        flushTimer->updateTimeout(std::chrono::milliseconds(REMEMBER_DEBOUNCE_MS));
    }

    void flush() {
        if (flushTimer)
            flushTimer->updateTimeout(std::nullopt);

        const auto ENTRIES = std::move(pending);
        pending.clear();

        for (const auto& [app, size] : ENTRIES) {
            const auto PATH = sizeFile(app);
            if (!PATH)
                continue;

            std::error_code ec;
            fs::create_directories(PATH->parent_path(), ec);
            if (ec)
                continue;

            const auto    TEMP = fs::path{*PATH}.concat(std::format(".{}.new", getpid()));
            std::ofstream out{TEMP, std::ios::trunc};
            out << std::format("{} {}\n", std::round(size.x), std::round(size.y));
            out.close();
            if (out)
                fs::rename(TEMP, *PATH, ec);
            if (!out || ec)
                fs::remove(TEMP, ec);
        }
    }

    std::unordered_map<std::string, Vector2D> pending;
    SP<CEventLoopTimer>                       flushTimer;
    CEventLoopManager*                        timerManager = nullptr;
};

static SRememberedSizeStore& rememberedSizeStore() {
    static SRememberedSizeStore store;
    return store;
}

static std::map<WP<ITarget>, CBox>& savedFloatingBoxes() {
    static std::map<WP<ITarget>, CBox> boxes;
    return boxes;
}

static void pruneSavedFloatingBoxes() {
    std::erase_if(savedFloatingBoxes(), [](const auto& kv) { return kv.first.expired(); });
}

static void saveFloatingBox(const SP<ITarget>& target, const CBox& localBox) {
    if (!target || localBox.w <= MIN_FLOATING_DIM || localBox.h <= MIN_FLOATING_DIM)
        return;

    pruneSavedFloatingBoxes();
    savedFloatingBoxes()[target] = localBox;
}

static std::optional<CBox> takeSavedFloatingBox(const SP<ITarget>& target) {
    pruneSavedFloatingBoxes();
    auto&      boxes = savedFloatingBoxes();
    const auto IT    = boxes.find(target);
    if (IT == boxes.end())
        return std::nullopt;

    const CBox BOX = IT->second;
    boxes.erase(IT);
    return BOX;
}

static Vector2D monitorOriginFor(const SP<CSpace>& space, const SP<ITarget>& target) {
    if (space && space->workspace()) {
        if (const auto MON = space->workspace()->m_monitor.lock())
            return MON->m_position;
    }
    if (target && target->window()) {
        if (const auto MON = target->window()->m_monitor.lock())
            return MON->m_position;
    }
    return {};
}

CDefaultFloatingAlgorithm::CDefaultFloatingAlgorithm() {
    m_windowCloseListener = Event::bus()->m_events.window.close.listen([this](PHLWINDOW window) { recordTargetSize(window); });

    m_exitListener = Event::bus()->m_events.exit.listen([this] {
        flushSpaceTargets();
        rememberedSizeStore().flush();
    });

    Animation::mgr()->createAnimation(Vector2D{}, m_previewPos, Config::animationTree()->getAnimationPropertyConfig("windowsMove"), AVARDAMAGE_NONE);
    Animation::mgr()->createAnimation(Vector2D{}, m_previewSize, Config::animationTree()->getAnimationPropertyConfig("windowsMove"), AVARDAMAGE_NONE);
    Animation::mgr()->createAnimation(0.F, m_previewAlpha, Config::animationTree()->getAnimationPropertyConfig("fadeIn"), AVARDAMAGE_NONE);

    const auto DAMAGE_CB = [this](auto) { damagePreview(); };
    m_previewPos->setUpdateCallback(DAMAGE_CB);
    m_previewSize->setUpdateCallback(DAMAGE_CB);
    m_previewAlpha->setUpdateCallback(DAMAGE_CB);
}

CDefaultFloatingAlgorithm::~CDefaultFloatingAlgorithm() {
    try {
        if (!m_previewDamagedBox.empty() && g_pHyprRenderer && (!g_pCompositor || !g_pCompositor->m_isShuttingDown))
            g_pHyprRenderer->damageBox(m_previewDamagedBox);
        if (g_pCompositor && g_pCompositor->m_isShuttingDown) {
            flushSpaceTargets();
            rememberedSizeStore().flush();
        }
    } catch (...) { ; }
}

void CDefaultFloatingAlgorithm::flushSpaceTargets() {
    if (!m_parent || !m_parent->space())
        return;

    for (const auto& weakTarget : m_parent->space()->targets()) {
        const auto TARGET = weakTarget.lock();
        if (TARGET && TARGET->floating())
            recordTargetSize(TARGET->window());
    }
}

void CDefaultFloatingAlgorithm::initAreaIfUnset() {
    if (m_haveArea)
        return;

    const auto AREA = m_parent->space()->workArea(true);
    if (AREA.empty())
        return;

    m_haveArea = true;
    m_area     = AREA;
}

void CDefaultFloatingAlgorithm::recordTargetSize(const PHLWINDOW& window) {
    if (!window || window->m_workspace != m_parent->space()->workspace())
        return;

    if (!window->mapped() || (window->isHidden() && !window->isMinimized()) || !window->isFloating() || Fullscreen::controller()->isFullscreen(window))
        return;

    const auto TARGET = window->layoutTarget();
    if (!isEligibleForAutoFloating(window) || m_tiledTargets.contains(TARGET))
        return;

    const auto IT = m_datas.find(TARGET);
    rememberedSizeStore().record(window->metadata().initialAppID(), IT != m_datas.end() && IT->second.fullSize ? *IT->second.fullSize : TARGET->position().size());
    if (PROTO::sessionManagement)
        PROTO::sessionManagement->recordWindowState(window);
}

std::optional<CBox> CDefaultFloatingAlgorithm::placeNewTarget(SP<ITarget> target, const std::optional<Vector2D>& desiredSize, bool hasClientPos, bool posOverridden) {
    const auto WINDOW = target->window();
    if (!WINDOW || !(WINDOW->m_state & Desktop::View::WINDOW_STATE_FIRST_MAP))
        return std::nullopt;

    if (posOverridden || hasClientPos)
        return std::nullopt;

    if (!isEligibleForAutoFloating(WINDOW))
        return std::nullopt;

    static auto        PPLACEMENT = CConfigValue<Config::STRING>("general:floating_placement");
    static auto        PWIDTHCAP  = CConfigValue<Config::FLOAT>("general:floating_width_cap");
    static auto        PHEIGHTCAP = CConfigValue<Config::FLOAT>("general:floating_height_cap");

    const auto         WORK_AREA = m_parent->space()->workArea(true);
    const auto         EXTENTS   = WINDOW->getWindowExtentsUnified(Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS);

    const Vector2D     ROOM      = (WORK_AREA.size() - EXTENTS.topLeft - EXTENTS.bottomRight).getComponentMax({1, 1});
    const Vector2D     CAP_SCALE = {std::clamp(sc<double>(*PWIDTHCAP), 0.05, 1.0), std::clamp(sc<double>(*PHEIGHTCAP), 0.05, 1.0)};
    const Vector2D     CAP       = (ROOM * CAP_SCALE).getComponentMax({1, 1});
    const Vector2D     MIN_HINT  = target->minSize().value_or(Vector2D{1, 1}).getComponentMax({1, 1});
    const Vector2D     MAX_HINT  = target->maxSize().value_or(Math::VECTOR2D_MAX).getComponentMax(MIN_HINT);

    const auto         REMEMBERED = rememberedSizeStore().read(WINDOW->metadata().initialAppID());
    const Vector2D     PREFERRED  = REMEMBERED.value_or(desiredSize ? desiredSize->clamp({1, 1}, CAP) : CAP);
    const Vector2D     LIMIT      = MAX_HINT.clamp({1, 1}, ROOM).getComponentMax(MIN_HINT);
    const Vector2D     SIZE       = PREFERRED.clamp(MIN_HINT, LIMIT).round();

    const Vector2D     ORIGIN = WORK_AREA.pos() + EXTENTS.topLeft;
    const Vector2D     TRAVEL = (ROOM - SIZE).getComponentMax({0, 0});
    const Vector2D     CENTER = (ORIGIN + TRAVEL / 2.0).round();

    const std::string& MODE = *PPLACEMENT;
    if (MODE == "center")
        return CBox{CENTER, SIZE};

    std::vector<CBox> occupied;
    for (const auto& weakOther : m_parent->space()->targets()) {
        const auto OTHER = weakOther.lock();
        if (!OTHER || OTHER == target || !OTHER->floating())
            continue;

        const auto OTHER_WIN = OTHER->window();
        if (!OTHER_WIN || OTHER_WIN->isHidden())
            continue;

        occupied.emplace_back(OTHER->position());
    }

    if (MODE == "cascade") {
        const double MAX_OFFSET      = std::max(TRAVEL.x, TRAVEL.y);
        const int    MAX_STEPS       = sc<int>(std::floor(MAX_OFFSET / CASCADE_STEP));
        const auto   POS_IS_OCCUPIED = [&occupied](const Vector2D& pos) { return std::ranges::any_of(occupied, [&pos](const CBox& b) { return b.pos() == pos; }); };

        for (int step = 0; step <= MAX_STEPS; ++step) {
            const double   OFFSET = step * CASCADE_STEP;
            const Vector2D POS    = (CENTER + Vector2D{OFFSET, OFFSET}).clamp(ORIGIN, ORIGIN + TRAVEL).round();
            if (!POS_IS_OCCUPIED(POS))
                return CBox{POS, SIZE};
        }

        for (int step = 1; step <= MAX_STEPS; ++step) {
            const double   OFFSET = step * CASCADE_STEP;
            const Vector2D POS    = (CENTER - Vector2D{OFFSET, OFFSET}).clamp(ORIGIN, ORIGIN + TRAVEL).round();
            if (!POS_IS_OCCUPIED(POS))
                return CBox{POS, SIZE};
        }

        return CBox{CENTER, SIZE};
    }

    constexpr std::array<double, 5> FRACTIONS = {0.5, 0.25, 0.75, 0.0, 1.0};
    CBox                            bestBox   = {CENTER, SIZE};
    double                          bestArea  = std::numeric_limits<double>::max();

    for (const double FY : FRACTIONS) {
        for (const double FX : FRACTIONS) {
            const Vector2D POS = (ORIGIN + TRAVEL * Vector2D{FX, FY}).round();
            const CBox     CANDIDATE{POS, SIZE};

            double         overlapArea = 0.0;
            for (const auto& other : occupied) {
                const CBox INTER = CANDIDATE.intersection(other);
                if (!INTER.empty())
                    overlapArea += INTER.w * INTER.h;
            }

            if (overlapArea <= 0.0)
                return CANDIDATE;

            if (overlapArea < bestArea) {
                bestArea = overlapArea;
                bestBox  = CANDIDATE;
            }
        }
    }

    return bestBox;
}

void CDefaultFloatingAlgorithm::newTarget(SP<ITarget> target) {
    initAreaIfUnset();

    const auto WORK_AREA    = m_parent->space()->workArea(true);
    const auto DESIRED_GEOM = target->desiredGeometry();
    const auto MONITOR_POS  = m_parent->space()->workspace()->m_monitor->logicalBox().pos();

    CBox       windowGeometry;

    if (!DESIRED_GEOM) {
        switch (DESIRED_GEOM.error()) {
            case GEOMETRY_INVALID_DESIRED: {
                // if the desired is invalid, we hide the window.
                if (target->type() == TARGET_TYPE_WINDOW)
                    dynamicPointerCast<CWindowTarget>(target)->window()->setHidden(true);
                return;
            }
            case GEOMETRY_NO_DESIRED: {
                // add a default geom
                windowGeometry = CBox{WORK_AREA.middle() - DEFAULT_SIZE / 2.F, DEFAULT_SIZE};
                break;
            }
        }
    } else {
        if (DESIRED_GEOM->pos)
            windowGeometry = CBox{DESIRED_GEOM->pos.value(), DESIRED_GEOM->size};
        else
            windowGeometry = CBox{WORK_AREA.middle() - DESIRED_GEOM->size / 2.F, DESIRED_GEOM->size};
    }

    bool posOverridden = false;

    if (target->window() && (target->window()->m_state & Desktop::View::WINDOW_STATE_FIRST_MAP)) {
        const auto WINDOW = target->window();

        // set this here so that expressions can use it. This could be wrong of course.
        WINDOW->sizeAnimation()->setValueAndWarp(DESIRED_GEOM ? DESIRED_GEOM->size : DEFAULT_SIZE);

        if (const auto SESSION_BOX = PROTO::sessionManagement ? PROTO::sessionManagement->takeFloatingBoxRestore(WINDOW) : std::nullopt) {
            windowGeometry = fitBoxInWorkArea(CBox{SESSION_BOX->pos() + MONITOR_POS, SESSION_BOX->size()}, target, true);
            posOverridden  = true;
            WINDOW->sizeAnimation()->setValueAndWarp(windowGeometry.size());
        }

        if (WINDOW->m_ruleApplicator->static_.size) {
            const auto COMPUTED = WINDOW->calculateExpression(*WINDOW->m_ruleApplicator->static_.size);
            if (!COMPUTED)
                LOG(Log::ERR, "failed to parse {} as an expression", WINDOW->m_ruleApplicator->static_.size->toString());
            else {
                windowGeometry.w = COMPUTED->x;
                windowGeometry.h = COMPUTED->y;

                // update the size for position expressions to use.
                WINDOW->sizeAnimation()->setValueAndWarp(*COMPUTED);
            }
        }

        if (WINDOW->m_ruleApplicator->static_.position) {
            const auto COMPUTED = WINDOW->calculateExpression(*WINDOW->m_ruleApplicator->static_.position);
            if (!COMPUTED)
                LOG(Log::ERR, "failed to parse {} as an expression", WINDOW->m_ruleApplicator->static_.position->toString());
            else {
                windowGeometry.x = COMPUTED->x + MONITOR_POS.x;
                windowGeometry.y = COMPUTED->y + MONITOR_POS.y;
                posOverridden    = true;
            }
        }

        if (WINDOW->m_ruleApplicator->static_.center.value_or(false)) {
            const auto POS   = WORK_AREA.middle() - windowGeometry.size() / 2.f;
            windowGeometry.x = POS.x;
            windowGeometry.y = POS.y;
            posOverridden    = true;
        }
    } else if (target->lastFloatingSize().x > 5 && target->lastFloatingSize().y > 5) {
        windowGeometry.w = target->lastFloatingSize().x;
        windowGeometry.h = target->lastFloatingSize().y;
    }

    if (!posOverridden && (!DESIRED_GEOM || !DESIRED_GEOM->pos))
        windowGeometry = CBox{WORK_AREA.middle() - windowGeometry.size() / 2.F, windowGeometry.size()};

    const std::optional<Vector2D> DESIRED_SIZE   = DESIRED_GEOM ? std::optional<Vector2D>{DESIRED_GEOM->size} : std::nullopt;
    const bool                    HAS_CLIENT_POS = DESIRED_GEOM && DESIRED_GEOM->pos;
    if (const auto PLACED = placeNewTarget(target, DESIRED_SIZE, HAS_CLIENT_POS, posOverridden); PLACED)
        target->setPositionGlobal(*PLACED);
    else {
        static auto PFORCEONSCREEN = CConfigValue<Config::INTEGER>("misc:new_float_force_onscreen");
        CBox        finalGeometry;
        switch (*PFORCEONSCREEN) {
            default:
            case 0: finalGeometry = windowGeometry; break;
            case 1: finalGeometry = fitBoxInWorkArea(windowGeometry, target, false); break;
            case 2: finalGeometry = fitBoxInWorkArea(windowGeometry, target, true); break;
        }

        const bool OVERRIDE_REDIRECT = target->window() && target->window()->backend().traits().overrideRedirect;
        if (!posOverridden && DESIRED_GEOM && DESIRED_GEOM->pos && !OVERRIDE_REDIRECT)
            setPositionGlobal(target, finalGeometry);
        else
            target->setPositionGlobal(finalGeometry);
    }

    // TODO: not very OOP, is it?
    if (const auto WTARGET = dynamicPointerCast<CWindowTarget>(target); WTARGET) {
        const auto PWINDOW = WTARGET->window();
        const auto TRAITS  = PWINDOW->backend().traits();

        if (TRAITS.suggestsNoBorder || (PWINDOW->backend().isX11() && TRAITS.overrideRedirect))
            PWINDOW->finishAnimation();

        if (!TRAITS.overrideRedirect)
            Desktop::windowState()->raise(PWINDOW);
        else
            PWINDOW->acknowledgeClientGeometry(PWINDOW->geometricBox(Desktop::View::IGeometric::GEOMETRIC_GOAL));
    }

    updateTarget(target);
}

void CDefaultFloatingAlgorithm::movedTarget(SP<ITarget> target, std::optional<Vector2D> focalPoint) {
    initAreaIfUnset();

    if (target->window() && (target->window()->m_state & Desktop::View::WINDOW_STATE_PINNED)) {
        // check if we intersect at all.

        const auto BOX = target->position();

        if (!m_parent->space() || !m_parent->space()->workspace() || !m_parent->space()->workspace()->m_monitor)
            return;

        const auto THIS_BOX = m_parent->space()->workspace()->m_monitor->logicalBox();

        if (!THIS_BOX.intersection(BOX).empty()) {
            updateTarget(target);
            return;
        }
    }

    auto       LAST_SIZE    = target->lastFloatingSize();
    const auto CURRENT_SIZE = target->position().size();

    // ignore positioning a dragged target
    if (g_layoutManager->dragController()->target() == target)
        return;

    if (LAST_SIZE.x < 5 || LAST_SIZE.y < 5) {
        const auto DESIRED = target->desiredGeometry();
        LAST_SIZE          = DESIRED ? DESIRED->size : DEFAULT_SIZE;
    }

    CBox wantPos;

    if (target->wasTiling()) {
        if (const auto SAVED = takeSavedFloatingBox(target)) {
            const Vector2D MON_ORIGIN = monitorOriginFor(m_parent ? m_parent->space() : nullptr, target);
            wantPos                   = CBox{MON_ORIGIN + SAVED->pos(), SAVED->size()};
        } else {
            // Avoid floating toggles that don't change size, they aren't easily visible to the user
            if (std::abs(LAST_SIZE.x - CURRENT_SIZE.x) < 5 && std::abs(LAST_SIZE.y - CURRENT_SIZE.y) < 5)
                LAST_SIZE += Vector2D{10, 10};

            // calculate new position
            const auto OLD_CENTER = target->position().middle();

            // put around the current center
            wantPos = CBox{OLD_CENTER - LAST_SIZE / 2.F, LAST_SIZE};
        }
    } else {
        // calculate new position
        const auto THIS_MON_POS = m_parent->space()->workspace()->m_monitor->m_position;
        const auto OLD_POS      = target->position().pos();
        const auto MON_FROM_OLD = State::monitorState()->query().vec(OLD_POS).run();
        const auto NEW_POS      = MON_FROM_OLD ? OLD_POS - MON_FROM_OLD->m_position + THIS_MON_POS : OLD_POS;

        wantPos = CBox{NEW_POS, LAST_SIZE};
    }

    setPositionGlobal(target, wantPos);

    updateTarget(target);
}

CBox CDefaultFloatingAlgorithm::fitBoxInWorkArea(const CBox& box, SP<ITarget> t, bool fully) {
    const auto WORK_AREA = m_parent->space()->workArea(true);
    const auto EXTENTS   = t->window() ? t->window()->getWindowExtentsUnified(Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS) : SBoxExtents{};
    CBox       targetBox = box.copy().addExtents(EXTENTS);

    if (fully) {
        targetBox.x = std::max(targetBox.x, WORK_AREA.x);
        targetBox.y = std::max(targetBox.y, WORK_AREA.y);

        if (targetBox.x + targetBox.w > WORK_AREA.x + WORK_AREA.w)
            targetBox.x = WORK_AREA.x + WORK_AREA.w - targetBox.w;

        if (targetBox.y + targetBox.h > WORK_AREA.y + WORK_AREA.h)
            targetBox.y = WORK_AREA.y + WORK_AREA.h - targetBox.h;

    } else {
        // If we'd move offscreen, place centerpoint on nearest edge instead
        if (targetBox.intersection(WORK_AREA).empty()) {

            targetBox.x = std::max(targetBox.x, WORK_AREA.x - (targetBox.w / 2.F));
            targetBox.y = std::max(targetBox.y, WORK_AREA.y - (targetBox.h / 2.F));

            if (targetBox.x > WORK_AREA.x + WORK_AREA.w)
                targetBox.x = WORK_AREA.x + WORK_AREA.w - (targetBox.w / 2.F);

            if (targetBox.y > WORK_AREA.y + WORK_AREA.h)
                targetBox.y = WORK_AREA.y + WORK_AREA.h - (targetBox.h / 2.F);
        }
    }

    return targetBox.addExtents(SBoxExtents{.topLeft = -EXTENTS.topLeft, .bottomRight = -EXTENTS.bottomRight});
}

void CDefaultFloatingAlgorithm::removeTarget(SP<ITarget> target) {
    const CBox POS = target->position();
    target->rememberFloatingSize(POS.size());

    if (!target->window() || !Fullscreen::controller()->isFullscreen(target->window())) {
        const Vector2D MON_ORIGIN = monitorOriginFor(m_parent ? m_parent->space() : nullptr, target);
        CBox           localBox{POS.pos() - MON_ORIGIN, POS.size()};
        if (const auto IT = m_datas.find(target); IT != m_datas.end() && IT->second.savedLocalBox)
            localBox = *IT->second.savedLocalBox;
        saveFloatingBox(target, localBox);
    }

    std::optional<CBox> departedTiledOuter;
    if (const auto IT = m_tiledTargets.find(target); IT != m_tiledTargets.end() && boxMatchesWithin(POS, IT->second.tiledBox, EDGE_TILE_MATCH_TOLERANCE))
        departedTiledOuter = POS.copy().addExtents(reservedExtents(target));

    m_datas.erase(target);
    m_tiledTargets.erase(target);

    if (departedTiledOuter)
        reclaimSubdividedColumn(target, *departedTiledOuter);

    if (m_dragTarget.lock() == target) {
        m_dragTarget.reset();
        m_preDragBox = {};
    }

    if (m_previewTarget.lock() == target)
        setPreviewGoal(std::nullopt, nullptr);

    if (m_splitResize.active) {
        const auto matches = [&](const auto& vec) {
            return std::ranges::any_of(vec, [&](const SSplitResizeMember& m) { return m.target.lock() == target; });
        };
        if (m_splitResize.target.lock() == target || matches(m_splitResize.leftSide) || matches(m_splitResize.rightSide) || matches(m_splitResize.topSide) ||
            matches(m_splitResize.bottomSide))
            resizeDragEnded(m_splitResize.target.lock());
    }
}

void CDefaultFloatingAlgorithm::resizeTarget(const Vector2D& Δ, SP<ITarget> target, eRectCorner corner) {
    auto pos = target->position();
    pos.w += Δ.x;
    pos.h += Δ.y;
    pos.translate(-Δ / 2.F);
    setPositionGlobal(target, pos);

    if (g_layoutManager->dragController()->target() == target)
        target->warpPositionSize();

    updateTarget(target);
}

void CDefaultFloatingAlgorithm::moveTarget(const Vector2D& Δ, SP<ITarget> target) {
    auto pos = target->position();
    pos.translate(Δ);
    setPositionGlobal(target, pos);

    if (g_layoutManager->dragController()->target() == target)
        target->warpPositionSize();

    updateTarget(target);
}

void CDefaultFloatingAlgorithm::swapTargets(SP<ITarget> a, SP<ITarget> b) {
    auto posABackup = a->position();
    setPositionGlobal(a, b->position());
    setPositionGlobal(b, posABackup);

    updateTarget(a);
    updateTarget(b);
}

void CDefaultFloatingAlgorithm::moveTargetInDirection(SP<ITarget> t, Math::eDirection dir, bool silent) {
    auto       pos  = t->position();
    auto       work = m_parent->space()->workArea(true);

    const auto EXTENTS = t->window() ? t->window()->getWindowExtentsUnified(Desktop::View::RESERVED_EXTENTS) : SBoxExtents{};

    switch (dir) {
        case Math::DIRECTION_LEFT: pos.x = work.x + EXTENTS.topLeft.x; break;
        case Math::DIRECTION_RIGHT: pos.x = work.x + work.w - pos.w - EXTENTS.bottomRight.x; break;
        case Math::DIRECTION_UP: pos.y = work.y + EXTENTS.topLeft.y; break;
        case Math::DIRECTION_DOWN: pos.y = work.y + work.h - pos.h - EXTENTS.bottomRight.y; break;
        default: LOG(Log::ERR, "Invalid direction in CDefaultFloatingAlgorithm::moveTargetInDirection"); break;
    }

    setPositionGlobal(t, pos);

    updateTarget(t);
    postWindowGeom(t);
}

void CDefaultFloatingAlgorithm::recenter(SP<ITarget> t) {
    if (!m_datas.contains(t)) {
        IFloatingAlgorithm::recenter(t);
        return;
    }

    setPositionGlobal(t, m_datas.at(t).lastBox);
    updateTarget(t);
    postWindowGeom(t);
}

void CDefaultFloatingAlgorithm::recalculate(eRecalculateReason reason) {
    IFloatingAlgorithm::recalculate(reason);

    const auto SPACE = m_parent->space();
    if (Fullscreen::controller()->hasFullscreen(SPACE->workspace(), true))
        return;

    m_defaultFullscreenHandler->syncTargetSizeAndPosition();

    const auto AREA = SPACE->workArea(true);
    if (AREA.empty())
        return;

    if (!m_haveArea) {
        m_haveArea = true;
        m_area     = AREA;
        return;
    }

    if (AREA == m_area)
        return;

    m_area = AREA;

    pruneExpiredTargets();

    const auto     WORKSPACE  = SPACE->workspace();
    const auto     MONITOR    = WORKSPACE ? WORKSPACE->m_monitor.lock() : nullptr;
    const Vector2D MON_ORIGIN = MONITOR ? MONITOR->m_position : AREA.pos();

    for (const auto& weakTarget : SPACE->targets()) {
        const auto TARGET = weakTarget.lock();
        if (!TARGET || !TARGET->floating() || g_layoutManager->dragController()->target() == TARGET)
            continue;

        const auto WINDOW = TARGET->window();
        if (!WINDOW || !WINDOW->mapped() || WINDOW->isHidden() || (WINDOW->m_state & Desktop::View::WINDOW_STATE_PINNED) || Fullscreen::controller()->isFullscreen(WINDOW))
            continue;

        const CBox POS      = TARGET->position();
        const auto RESERVED = reservedExtents(TARGET);

        if (const auto IT = m_tiledTargets.find(TARGET); IT != m_tiledTargets.end()) {
            if (boxMatchesWithin(POS, IT->second.tiledBox, EDGE_TILE_MATCH_TOLERANCE) && IT->second.relArea.w > 0.0) {
                const CBox& REL   = IT->second.relArea;
                const CBox  OUTER = CBox{AREA.x + (REL.x * AREA.w), AREA.y + (REL.y * AREA.h), REL.w * AREA.w, REL.h * AREA.h}.round();
                setTargetGeom(insetForReserved(OUTER, RESERVED), TARGET);
                IT->second.tiledBox = TARGET->position();
                continue;
            }
            m_tiledTargets.erase(IT);
        }

        const auto DATA = m_datas.find(TARGET);
        const CBox DESIRED = (DATA != m_datas.end() && DATA->second.savedLocalBox) ?
            CBox{MON_ORIGIN + DATA->second.savedLocalBox->pos(), DATA->second.savedLocalBox->size()} :
            CBox{POS.pos(), DATA != m_datas.end() ? DATA->second.fullSize.value_or(POS.size()) : POS.size()};

        const CBox USABLE = insetForReserved(AREA, RESERVED);
        CBox       b{DESIRED.pos(), Vector2D{std::min(DESIRED.w, USABLE.w), std::min(DESIRED.h, USABLE.h)}};
        b.x = std::clamp(b.x, USABLE.x, std::max(USABLE.x, USABLE.x + USABLE.w - b.w));
        b.y = std::clamp(b.y, USABLE.y, std::max(USABLE.y, USABLE.y + USABLE.h - b.h));
        b.round();

        if (b != POS)
            setPositionGlobal(TARGET, b);

        if (DATA != m_datas.end()) {
            const CBox DESIRED_ROUNDED = DESIRED.copy().round();
            const CBox LOCAL_DESIRED   = CBox{DESIRED.pos() - MON_ORIGIN, DESIRED.size()};
            DATA->second.savedLocalBox = b == DESIRED_ROUNDED ? std::nullopt : std::optional{LOCAL_DESIRED};
            DATA->second.fullSize      = b.size() == DESIRED.size() ? std::nullopt : std::optional{DESIRED.size()};
        }
    }
}

void CDefaultFloatingAlgorithm::pruneExpiredTargets() {
    std::erase_if(m_datas, [](const auto& kv) { return kv.first.expired(); });
    std::erase_if(m_tiledTargets, [](const auto& kv) { return kv.first.expired(); });
    pruneSavedFloatingBoxes();
}

void CDefaultFloatingAlgorithm::damagePreview() {
    if (!m_previewDamagedBox.empty())
        g_pHyprRenderer->damageBox(m_previewDamagedBox);

    if (m_previewAlpha->value() <= 0.F) {
        m_previewDamagedBox = {};
        return;
    }

    const CBox CUR_BOX = {m_previewPos->value(), m_previewSize->value()};
    if (CUR_BOX.empty()) {
        m_previewDamagedBox = {};
        return;
    }

    m_previewDamagedBox = CUR_BOX.copy().expand(2);
    g_pHyprRenderer->damageBox(m_previewDamagedBox);
}

void CDefaultFloatingAlgorithm::resetPreview() {
    m_previewGoalBox.reset();
    m_previewTarget.reset();
    m_previewAlpha->setValueAndWarp(0.F);
    damagePreview();
}

void CDefaultFloatingAlgorithm::setPreviewGoal(const std::optional<CBox>& box, const SP<ITarget>& target) {
    const bool SAME_EMPTY = !box && !m_previewGoalBox;
    const bool SAME_BOX   = box && m_previewGoalBox && box->pos() == m_previewGoalBox->pos() && box->size() == m_previewGoalBox->size();
    if (SAME_EMPTY || SAME_BOX)
        return;

    static auto PANIMENABLED = CConfigValue<Config::BOOL>("animations:enabled");

    if (!box) {
        m_previewGoalBox.reset();
        m_previewTarget.reset();
        m_previewAlpha->setConfig(Config::animationTree()->getAnimationPropertyConfig("fadeOut"));
        *m_previewAlpha = 0.F;
        if (!*PANIMENABLED)
            m_previewAlpha->warp();
        damagePreview();
        return;
    }

    const bool WAS_HIDDEN = m_previewAlpha->value() <= 0.F;
    m_previewGoalBox      = *box;
    m_previewTarget       = target;

    if (WAS_HIDDEN && target) {
        const CBox START = target->position().addExtents(reservedExtents(target));
        m_previewPos->setValueAndWarp(START.pos());
        m_previewSize->setValueAndWarp(START.size());
    }

    const auto MOVE_CFG = Config::animationTree()->getAnimationPropertyConfig("windowsMove");
    m_previewPos->setConfig(MOVE_CFG);
    m_previewSize->setConfig(MOVE_CFG);
    m_previewAlpha->setConfig(Config::animationTree()->getAnimationPropertyConfig("fadeIn"));

    *m_previewPos   = box->pos();
    *m_previewSize  = box->size();
    *m_previewAlpha = 1.F;

    if (!*PANIMENABLED) {
        m_previewPos->warp();
        m_previewSize->warp();
        m_previewAlpha->warp();
    }

    damagePreview();
}

CDefaultFloatingAlgorithm::SEdgeZoneResult CDefaultFloatingAlgorithm::evaluateEdgeZone(const SP<ITarget>& target, const Vector2D& pointer) const {
    static auto PENABLED            = CConfigValue<Config::BOOL>("general:floating_edge_tiling");
    static auto PTHRESHOLD          = CConfigValue<Config::INTEGER>("general:floating_edge_threshold");
    static auto PALLOWPINFULLSCREEN = CConfigValue<Config::BOOL>("binds:allow_pin_fullscreen");

    if (!*PENABLED || !target || !target->window())
        return {};

    const auto TARGET_SPACE = target->space() ? target->space() : m_parent->space();
    const auto WORKSPACE    = TARGET_SPACE->workspace();
    auto       monitor      = WORKSPACE ? WORKSPACE->m_monitor.lock() : nullptr;
    if (!monitor)
        monitor = target->window()->m_monitor.lock();
    if (!monitor)
        return {};

    const auto MIN_HINT = target->minSize();
    const auto MAX_HINT = target->maxSize();
    if (MIN_HINT && MAX_HINT && MIN_HINT->x == MAX_HINT->x && MIN_HINT->y == MAX_HINT->y)
        return {};

    const CBox MON = monitor->logicalBox();
    if (!MON.containsPoint(pointer))
        return {};

    const CBox AREA = TARGET_SPACE->workArea(true);
    if (AREA.empty())
        return {};

    const double    THR    = std::max(sc<int>(*PTHRESHOLD), 1);
    const double    CORNER = THR * EDGE_TILE_CORNER_MULT;
    const double    HW     = std::round(AREA.w / 2.0);
    const double    HH     = std::round(AREA.h / 2.0);

    // Match an existing full-height column width when the user has already split-resized.
    double leftColW     = HW;
    double rightColX    = AREA.x + HW;
    double rightColW    = AREA.w - HW;
    bool   haveLeftCol  = false;
    bool   haveRightCol = false;
    for (const auto& weakT : TARGET_SPACE->targets()) {
        const auto T = weakT.lock();
        if (!isActiveTiledSibling(T, target))
            continue;
        const CBox OUTER = T->position().addExtents(reservedExtents(T));
        if (std::abs(OUTER.y - AREA.y) > SPLIT_SEAM_TOLERANCE || std::abs(OUTER.h - AREA.h) > SPLIT_SEAM_TOLERANCE)
            continue;
        if (OUTER.w < SPLIT_MIN_CLIENT_SIZE || OUTER.w > AREA.w - SPLIT_MIN_CLIENT_SIZE)
            continue;
        if (std::abs(OUTER.x - AREA.x) <= SPLIT_SEAM_TOLERANCE) {
            leftColW    = OUTER.w;
            haveLeftCol = true;
        } else if (std::abs((OUTER.x + OUTER.w) - (AREA.x + AREA.w)) <= SPLIT_SEAM_TOLERANCE) {
            rightColX    = OUTER.x;
            rightColW    = OUTER.w;
            haveRightCol = true;
        }
    }

    const bool      LEFT_EDGE  = pointer.x <= MON.x + THR && !State::monitorState()->query().relativeTo(monitor).inDirection(Math::DIRECTION_LEFT).run();
    const bool      RIGHT_EDGE = pointer.x >= MON.x + MON.w - THR && !State::monitorState()->query().relativeTo(monitor).inDirection(Math::DIRECTION_RIGHT).run();

    SEdgeZoneResult result;
    if (LEFT_EDGE) {
        if (pointer.y <= MON.y + CORNER) {
            result.box        = CBox{AREA.x, AREA.y, haveLeftCol ? leftColW : HW, HH};
            result.tiledEdges = Desktop::View::TILED_EDGE_LEFT | Desktop::View::TILED_EDGE_TOP;
        } else if (pointer.y >= MON.y + MON.h - CORNER) {
            result.box        = CBox{AREA.x, AREA.y + HH, haveLeftCol ? leftColW : HW, AREA.h - HH};
            result.tiledEdges = Desktop::View::TILED_EDGE_LEFT | Desktop::View::TILED_EDGE_BOTTOM;
        } else {
            const double W    = (!haveLeftCol && haveRightCol) ? std::max(SPLIT_MIN_CLIENT_SIZE, rightColX - AREA.x) : HW;
            result.box        = CBox{AREA.x, AREA.y, W, AREA.h};
            result.tiledEdges = Desktop::View::TILED_EDGE_LEFT | Desktop::View::TILED_EDGE_TOP | Desktop::View::TILED_EDGE_BOTTOM;
        }
    } else if (RIGHT_EDGE) {
        if (pointer.y <= MON.y + CORNER) {
            result.box        = CBox{haveRightCol ? rightColX : (AREA.x + HW), AREA.y, haveRightCol ? rightColW : (AREA.w - HW), HH};
            result.tiledEdges = Desktop::View::TILED_EDGE_RIGHT | Desktop::View::TILED_EDGE_TOP;
        } else if (pointer.y >= MON.y + MON.h - CORNER) {
            result.box        = CBox{haveRightCol ? rightColX : (AREA.x + HW), AREA.y + HH, haveRightCol ? rightColW : (AREA.w - HW), AREA.h - HH};
            result.tiledEdges = Desktop::View::TILED_EDGE_RIGHT | Desktop::View::TILED_EDGE_BOTTOM;
        } else {
            const double X    = (!haveRightCol && haveLeftCol) ? (AREA.x + leftColW) : (AREA.x + HW);
            const double W    = (AREA.x + AREA.w) - X;
            result.box        = CBox{X, AREA.y, W, AREA.h};
            result.tiledEdges = Desktop::View::TILED_EDGE_RIGHT | Desktop::View::TILED_EDGE_TOP | Desktop::View::TILED_EDGE_BOTTOM;
        }
    } else if (pointer.y <= MON.y + THR && !State::monitorState()->query().relativeTo(monitor).inDirection(Math::DIRECTION_UP).run()) {
        if ((target->window()->m_state & Desktop::View::WINDOW_STATE_PINNED) && !*PALLOWPINFULLSCREEN)
            return {};

        result.box      = AREA;
        result.maximize = true;
    }

    if (!result.box)
        return {};

    if (!fitsSizeHints(target, insetForReserved(*result.box, reservedExtents(target))))
        return {};

    return result;
}

void CDefaultFloatingAlgorithm::dragBegan(SP<ITarget> target, const Vector2D& pointer) {
    resetPreview();
    pruneExpiredTargets();

    if (!target)
        return;

    if (const auto IT = m_tiledTargets.find(target); IT != m_tiledTargets.end()) {
        const SEdgeTileData RECORD = IT->second;
        m_tiledTargets.erase(IT);
        if (const auto WIN = target->window())
            WIN->backend().setTiledEdges(Desktop::View::TILED_EDGE_NONE);

        const CBox POS      = target->position();
        const auto PRE_SIZE = RECORD.preTileBox.size();
        if (boxMatchesWithin(POS, RECORD.tiledBox, EDGE_TILE_MATCH_TOLERANCE) && PRE_SIZE.x > 0 && PRE_SIZE.y > 0) {
            const auto     RESERVED      = reservedExtents(target);
            const CBox     DEPARTED_OUTER = POS.copy().addExtents(RESERVED);
            const Vector2D REL           = {
                POS.w > 0 ? std::clamp((pointer.x - POS.x) / POS.w, 0.0, 1.0) : 0.5,
                POS.h > 0 ? std::clamp((pointer.y - POS.y) / POS.h, 0.0, 1.0) : 0.5,
            };
            Vector2D newPos = pointer - REL * PRE_SIZE;
            if (RESERVED.topLeft.y > 0 && pointer.y < POS.y && pointer.y >= POS.y - RESERVED.topLeft.y)
                newPos.y = POS.y;
            setTargetGeom(CBox{newPos.round(), PRE_SIZE}, target);
            reclaimSubdividedColumn(target, DEPARTED_OUTER);
        }
    }

    m_dragTarget = target;
    m_preDragBox = target->position();
}

void CDefaultFloatingAlgorithm::dragMoved(SP<ITarget> target, const Vector2D& pointer) {
    const auto ZONE = evaluateEdgeZone(target, pointer);
    setPreviewGoal(ZONE.box, ZONE.box ? target : nullptr);
}

void CDefaultFloatingAlgorithm::dragEnded(SP<ITarget> target, const Vector2D& pointer) {
    const auto ZONE = evaluateEdgeZone(target, pointer);
    setPreviewGoal(std::nullopt, nullptr);

    const CBox PRE_DRAG_BOX = (m_dragTarget.lock() == target && !m_preDragBox.empty()) ? m_preDragBox : (target ? target->position() : CBox{});
    m_dragTarget.reset();
    m_preDragBox = {};

    if (!ZONE.box || !target || !target->window())
        return;

    if (ZONE.maximize) {
        m_tiledTargets.erase(target);
        target->window()->backend().setTiledEdges(Desktop::View::TILED_EDGE_NONE);
        setTargetGeom(PRE_DRAG_BOX, target);
        Fullscreen::controller()->setFullscreenMode(target->window(), Fullscreen::FSMODE_MAXIMIZED, std::nullopt, std::nullopt);
        return;
    }

    initAreaIfUnset();
    const auto RESERVED = reservedExtents(target);
    setTargetGeom(insetForReserved(*ZONE.box, RESERVED), target);
    target->window()->backend().setTiledEdges(ZONE.tiledEdges);

    const CBox TILED_BOX = target->position();
    const CBox OUTER_BOX = TILED_BOX.copy().addExtents(RESERVED);
    const CBox AREA      = m_parent->space()->workArea(true);

    m_tiledTargets[target] = {
        .preTileBox = PRE_DRAG_BOX,
        .tiledBox   = TILED_BOX,
        .relArea    = relativeToArea(OUTER_BOX, AREA),
    };

    // Shrink any snapped sibling that strictly contains this zone into the remaining half.
    const auto SPACE = m_parent ? m_parent->space() : nullptr;
    if (!SPACE || AREA.empty())
        return;

    for (const auto& weakOther : SPACE->targets()) {
        const auto OTHER = weakOther.lock();
        if (!isActiveTiledSibling(OTHER, target))
            continue;

        const auto OTHER_RES   = reservedExtents(OTHER);
        const CBox OTHER_OUTER = OTHER->position().addExtents(OTHER_RES);

        std::optional<CBox> compOuter;
        const bool          SAME_COL = std::abs(OTHER_OUTER.x - OUTER_BOX.x) <= SPLIT_SEAM_TOLERANCE && std::abs(OTHER_OUTER.w - OUTER_BOX.w) <= SPLIT_SEAM_TOLERANCE;
        const bool          SAME_ROW = std::abs(OTHER_OUTER.y - OUTER_BOX.y) <= SPLIT_SEAM_TOLERANCE && std::abs(OTHER_OUTER.h - OUTER_BOX.h) <= SPLIT_SEAM_TOLERANCE;

        if (SAME_COL && OTHER_OUTER.h > OUTER_BOX.h + SPLIT_MIN_CLIENT_SIZE) {
            if (OUTER_BOX.y > OTHER_OUTER.y + SPLIT_MIN_CLIENT_SIZE &&
                std::abs((OUTER_BOX.y + OUTER_BOX.h) - (OTHER_OUTER.y + OTHER_OUTER.h)) <= SPLIT_SEAM_TOLERANCE) {
                compOuter = CBox{OTHER_OUTER.x, OTHER_OUTER.y, OTHER_OUTER.w, OUTER_BOX.y - OTHER_OUTER.y};
            } else if (std::abs(OUTER_BOX.y - OTHER_OUTER.y) <= SPLIT_SEAM_TOLERANCE &&
                       OUTER_BOX.y + OUTER_BOX.h < OTHER_OUTER.y + OTHER_OUTER.h - SPLIT_MIN_CLIENT_SIZE) {
                const double NEW_Y = OUTER_BOX.y + OUTER_BOX.h;
                compOuter          = CBox{OTHER_OUTER.x, NEW_Y, OTHER_OUTER.w, (OTHER_OUTER.y + OTHER_OUTER.h) - NEW_Y};
            }
        } else if (SAME_ROW && OTHER_OUTER.w > OUTER_BOX.w + SPLIT_MIN_CLIENT_SIZE) {
            if (OUTER_BOX.x > OTHER_OUTER.x + SPLIT_MIN_CLIENT_SIZE &&
                std::abs((OUTER_BOX.x + OUTER_BOX.w) - (OTHER_OUTER.x + OTHER_OUTER.w)) <= SPLIT_SEAM_TOLERANCE) {
                compOuter = CBox{OTHER_OUTER.x, OTHER_OUTER.y, OUTER_BOX.x - OTHER_OUTER.x, OTHER_OUTER.h};
            } else if (std::abs(OUTER_BOX.x - OTHER_OUTER.x) <= SPLIT_SEAM_TOLERANCE &&
                       OUTER_BOX.x + OUTER_BOX.w < OTHER_OUTER.x + OTHER_OUTER.w - SPLIT_MIN_CLIENT_SIZE) {
                const double NEW_X = OUTER_BOX.x + OUTER_BOX.w;
                compOuter          = CBox{NEW_X, OTHER_OUTER.y, (OTHER_OUTER.x + OTHER_OUTER.w) - NEW_X, OTHER_OUTER.h};
            }
        }

        if (!compOuter)
            continue;

        const CBox COMP_CLIENT = insetForReserved(*compOuter, OTHER_RES);
        if (!fitsSizeHints(OTHER, COMP_CLIENT))
            continue;

        setTargetGeom(COMP_CLIENT, OTHER);
        OTHER->window()->backend().setTiledEdges(tiledEdgesForBox(*compOuter, AREA));
        OTHER->damageEntire();
        syncTiledRecord(OTHER, OTHER_RES, AREA);
    }
}

uint8_t CDefaultFloatingAlgorithm::resizeDragBegan(SP<ITarget> target, eRectCorner corner, const Vector2D& pointer, bool forcedEdge) {
    if (m_splitResize.active)
        resizeDragEnded(m_splitResize.target.lock());

    pruneExpiredTargets();

    if (!target || !target->window() || !m_parent || !m_parent->space())
        return 0;

    const auto IT = m_tiledTargets.find(target);
    if (IT == m_tiledTargets.end() || !boxMatchesWithin(target->position(), IT->second.tiledBox, EDGE_TILE_MATCH_TOLERANCE))
        return 0;

    const auto SPACE = m_parent->space();
    const CBox AREA  = SPACE->workArea(true);
    if (AREA.empty())
        return 0;

    const auto makeMember = [](const SP<ITarget>& t) {
        const auto     RES = reservedExtents(t);
        const Vector2D LO  = t->minSize().value_or(Vector2D{MIN_FLOATING_DIM, MIN_FLOATING_DIM}).getComponentMax({MIN_FLOATING_DIM, MIN_FLOATING_DIM});
        const Vector2D HI  = t->maxSize().value_or(Math::VECTOR2D_MAX).getComponentMax(LO);
        return SSplitResizeMember{
            .target        = t,
            .startOuter    = t->position().addExtents(RES),
            .reserved      = RES,
            .minClientSize = LO,
            .maxClientSize = HI,
        };
    };

    const auto SELF_MEMBER = makeMember(target);
    const CBox SELF_OUTER  = SELF_MEMBER.startOuter;

    std::vector<SSplitResizeMember> candidates;
    for (const auto& weakT : SPACE->targets()) {
        const auto T = weakT.lock();
        if (isActiveTiledSibling(T, target))
            candidates.push_back(makeMember(T));
    }

    if (candidates.empty())
        return 0;

    const auto hasTarget = [](const std::vector<SSplitResizeMember>& list, const SP<ITarget>& t) {
        return std::ranges::any_of(list, [&](const SSplitResizeMember& m) { return m.target.lock() == t; });
    };

    // Collect connected tiled siblings on both sides of an interior horizontal or vertical seam.
    const auto collectAxis = [&](bool xAxis, bool highEdge, double& outSeam, std::vector<SSplitResizeMember>& outBefore, std::vector<SSplitResizeMember>& outAfter) -> bool {
        const auto posA  = [&](const CBox& b) { return xAxis ? b.x : b.y; };
        const auto lenA  = [&](const CBox& b) { return xAxis ? b.w : b.h; };
        const auto posB  = [&](const CBox& b) { return xAxis ? b.y : b.x; };
        const auto lenB  = [&](const CBox& b) { return xAxis ? b.h : b.w; };
        const auto ptrA  = xAxis ? pointer.x : pointer.y;
        const auto ptrB  = xAxis ? pointer.y : pointer.x;

        const double SEAM          = highEdge ? (posA(SELF_OUTER) + lenA(SELF_OUTER)) : posA(SELF_OUTER);
        const bool   INTERIOR      = SEAM > posA(AREA) + SPLIT_SEAM_TOLERANCE && SEAM < posA(AREA) + lenA(AREA) - SPLIT_SEAM_TOLERANCE;
        const bool   ON_CROSS_EDGE = std::abs(ptrB - posB(SELF_OUTER)) <= SPLIT_BORDER_EDGE_SLOP ||
            std::abs(ptrB - (posB(SELF_OUTER) + lenB(SELF_OUTER))) <= SPLIT_BORDER_EDGE_SLOP;
        if (!INTERIOR || (!forcedEdge && ON_CROSS_EDGE && std::abs(ptrA - SEAM) > SPLIT_SEAM_GRAB_SLOP))
            return false;

        std::vector<SSplitResizeMember> beforeSide;
        std::vector<SSplitResizeMember> afterSide;
        (highEdge ? beforeSide : afterSide).push_back(SELF_MEMBER);

        double spanMin = posB(SELF_OUTER);
        double spanMax = spanMin + lenB(SELF_OUTER);
        bool   added   = true;
        while (added) {
            added = false;
            for (const auto& c : candidates) {
                const auto CT = c.target.lock();
                if (!CT || hasTarget(beforeSide, CT) || hasTarget(afterSide, CT))
                    continue;
                const double OVERLAP = std::min(spanMax, posB(c.startOuter) + lenB(c.startOuter)) - std::max(spanMin, posB(c.startOuter));
                if (OVERLAP <= SPLIT_MIN_SPAN_OVERLAP)
                    continue;
                if (std::abs((posA(c.startOuter) + lenA(c.startOuter)) - SEAM) <= SPLIT_SEAM_TOLERANCE) {
                    beforeSide.push_back(c);
                } else if (std::abs(posA(c.startOuter) - SEAM) <= SPLIT_SEAM_TOLERANCE) {
                    afterSide.push_back(c);
                } else {
                    continue;
                }
                spanMin = std::min(spanMin, posB(c.startOuter));
                spanMax = std::max(spanMax, posB(c.startOuter) + lenB(c.startOuter));
                added   = true;
            }
        }

        if (beforeSide.empty() || afterSide.empty())
            return false;

        outSeam   = SEAM;
        outBefore = std::move(beforeSide);
        outAfter  = std::move(afterSide);
        return true;
    };

    SSplitResizeState state;
    state.target = target;

    if (edgeLeft(corner) || edgeRight(corner))
        state.hasX = collectAxis(true, edgeRight(corner), state.startSeamX, state.leftSide, state.rightSide);

    if (edgeTop(corner) || edgeBottom(corner))
        state.hasY = collectAxis(false, edgeBottom(corner), state.startSeamY, state.topSide, state.bottomSide);

    if (!state.hasX && !state.hasY)
        return 0;

    state.active  = true;
    m_splitResize = std::move(state);

    for (const auto* list : {&m_splitResize.leftSide, &m_splitResize.rightSide, &m_splitResize.topSide, &m_splitResize.bottomSide}) {
        for (const auto& m : *list) {
            if (const auto T = m.target.lock(); T && T != target && T->window())
                T->window()->backend().setResizing(true);
        }
    }

    return (m_splitResize.hasX ? 1 : 0) | (m_splitResize.hasY ? 2 : 0);
}

bool CDefaultFloatingAlgorithm::resizeDragMoved(SP<ITarget> target, const Vector2D& delta, eRectCorner /*corner*/) {
    if (!m_splitResize.active || m_splitResize.target.lock() != target || !m_parent || !m_parent->space())
        return false;

    const CBox AREA = m_parent->space()->workArea(true);

    const auto clampSeam = [](bool xAxis, double startSeam, double deltaAxis, const std::vector<SSplitResizeMember>& beforeSide,
                              const std::vector<SSplitResizeMember>& afterSide) -> double {
        double lo = -1e9;
        double hi = 1e9;
        auto   bounds = [&](const SSplitResizeMember& m, double& outMinLen, double& outMaxLen) {
            const double PAD   = xAxis ? (m.reserved.topLeft.x + m.reserved.bottomRight.x) : (m.reserved.topLeft.y + m.reserved.bottomRight.y);
            const double MIN_C = xAxis ? m.minClientSize.x : m.minClientSize.y;
            const double MAX_C = xAxis ? m.maxClientSize.x : m.maxClientSize.y;
            const double FLOOR = std::min(SPLIT_MIN_CLIENT_SIZE, MAX_C);
            outMinLen          = std::max(MIN_C, FLOOR) + PAD;
            outMaxLen          = MAX_C < 1e8 ? (MAX_C + PAD) : 1e9;
        };
        for (const auto& m : beforeSide) {
            double minLen = 0.0, maxLen = 0.0;
            bounds(m, minLen, maxLen);
            const double ORIGIN = xAxis ? m.startOuter.x : m.startOuter.y;
            lo                  = std::max(lo, ORIGIN + minLen);
            hi                  = std::min(hi, ORIGIN + maxLen);
        }
        for (const auto& m : afterSide) {
            double minLen = 0.0, maxLen = 0.0;
            bounds(m, minLen, maxLen);
            const double FAR = xAxis ? (m.startOuter.x + m.startOuter.w) : (m.startOuter.y + m.startOuter.h);
            hi               = std::min(hi, FAR - minLen);
            lo               = std::max(lo, FAR - maxLen);
        }
        return lo <= hi ? std::round(std::clamp(startSeam + deltaAxis, lo, hi)) : startSeam;
    };

    const double SEAM_X = m_splitResize.hasX ? clampSeam(true, m_splitResize.startSeamX, delta.x, m_splitResize.leftSide, m_splitResize.rightSide) : m_splitResize.startSeamX;
    const double SEAM_Y = m_splitResize.hasY ? clampSeam(false, m_splitResize.startSeamY, delta.y, m_splitResize.topSide, m_splitResize.bottomSide) : m_splitResize.startSeamY;

    struct SUpdatedOuter {
        SP<ITarget> target;
        CBox        outer;
        SBoxExtents reserved;
    };
    std::vector<SUpdatedOuter> updates;
    const auto                 findOrAdd = [&](const SSplitResizeMember& m) -> SUpdatedOuter* {
        const auto T = m.target.lock();
        if (!T)
            return nullptr;
        for (auto& u : updates) {
            if (u.target == T)
                return &u;
        }
        updates.push_back({.target = T, .outer = m.startOuter, .reserved = m.reserved});
        return &updates.back();
    };

    if (m_splitResize.hasX) {
        for (const auto& m : m_splitResize.leftSide) {
            if (auto* u = findOrAdd(m))
                u->outer.w = std::max(1.0, SEAM_X - u->outer.x);
        }
        for (const auto& m : m_splitResize.rightSide) {
            if (auto* u = findOrAdd(m)) {
                const double RIGHT = u->outer.x + u->outer.w;
                u->outer.x         = SEAM_X;
                u->outer.w         = std::max(1.0, RIGHT - SEAM_X);
            }
        }
    }

    if (m_splitResize.hasY) {
        for (const auto& m : m_splitResize.topSide) {
            if (auto* u = findOrAdd(m))
                u->outer.h = std::max(1.0, SEAM_Y - u->outer.y);
        }
        for (const auto& m : m_splitResize.bottomSide) {
            if (auto* u = findOrAdd(m)) {
                const double BOT = u->outer.y + u->outer.h;
                u->outer.y       = SEAM_Y;
                u->outer.h       = std::max(1.0, BOT - SEAM_Y);
            }
        }
    }

    for (const auto& u : updates) {
        setTargetGeom(insetForReserved(u.outer, u.reserved), u.target);
        u.target->warpPositionSize();
        u.target->damageEntire();
        syncTiledRecord(u.target, u.reserved, AREA);
    }

    return true;
}

void CDefaultFloatingAlgorithm::resizeDragEnded(SP<ITarget> target) {
    if (!m_splitResize.active)
        return;

    for (const auto* list : {&m_splitResize.leftSide, &m_splitResize.rightSide, &m_splitResize.topSide, &m_splitResize.bottomSide}) {
        for (const auto& m : *list) {
            if (const auto T = m.target.lock(); T && T != target && T->window())
                T->window()->backend().setResizing(false);
        }
    }

    m_splitResize = {};
}

std::optional<CBox> CDefaultFloatingAlgorithm::dragPreview() const {
    if (!m_previewGoalBox || m_previewTarget.expired())
        return std::nullopt;

    return m_previewGoalBox;
}

std::optional<SDragPreviewState> CDefaultFloatingAlgorithm::dragPreviewState() const {
    if (m_previewGoalBox && m_previewTarget.expired())
        return std::nullopt;

    const float ALPHA      = m_previewAlpha->value();
    const float GOAL_ALPHA = m_previewAlpha->goal();
    if (ALPHA <= 0.F && GOAL_ALPHA <= 0.F)
        return std::nullopt;

    return SDragPreviewState{
        .box       = {m_previewPos->value(), m_previewSize->value()},
        .goalBox   = {m_previewPos->goal(), m_previewSize->goal()},
        .alpha     = ALPHA,
        .goalAlpha = GOAL_ALPHA,
    };
}

bool CDefaultFloatingAlgorithm::isActiveTiledSibling(const SP<ITarget>& t, const SP<ITarget>& exclude) const {
    if (!t || t == exclude || !t->floating())
        return false;
    const auto W = t->window();
    if (!W || !W->mapped() || W->isHidden() || (W->m_state & Desktop::View::WINDOW_STATE_PINNED) || Fullscreen::controller()->isFullscreen(W))
        return false;
    const auto IT = m_tiledTargets.find(t);
    return IT != m_tiledTargets.end() && boxMatchesWithin(t->position(), IT->second.tiledBox, EDGE_TILE_MATCH_TOLERANCE);
}

void CDefaultFloatingAlgorithm::syncTiledRecord(const SP<ITarget>& t, const SBoxExtents& reserved, const CBox& area) {
    const auto IT = m_tiledTargets.find(t);
    if (IT == m_tiledTargets.end())
        return;
    const CBox TILED_BOX = t->position();
    IT->second.tiledBox  = TILED_BOX;
    if (area.w > 0.0 && area.h > 0.0)
        IT->second.relArea = relativeToArea(TILED_BOX.copy().addExtents(reserved), area);
}

void CDefaultFloatingAlgorithm::reclaimSubdividedColumn(const SP<ITarget>& departed, const CBox& departedOuter) {
    const auto SPACE = m_parent ? m_parent->space() : nullptr;
    if (!SPACE)
        return;

    const CBox AREA = SPACE->workArea(true);
    if (AREA.empty() || departedOuter.h >= AREA.h - SPLIT_MIN_CLIENT_SIZE)
        return;

    SP<ITarget> partner;
    CBox        partnerOuter;
    SBoxExtents partnerRes;
    int         matches = 0;

    for (const auto& weakT : SPACE->targets()) {
        const auto T = weakT.lock();
        if (!isActiveTiledSibling(T, departed))
            continue;

        const auto RES   = reservedExtents(T);
        const CBox OUTER = T->position().addExtents(RES);
        if (std::abs(OUTER.x - departedOuter.x) > SPLIT_SEAM_TOLERANCE || std::abs(OUTER.w - departedOuter.w) > SPLIT_SEAM_TOLERANCE)
            continue;

        const bool TOUCHES_ABOVE = std::abs((OUTER.y + OUTER.h) - departedOuter.y) <= SPLIT_SEAM_TOLERANCE;
        const bool TOUCHES_BELOW = std::abs(OUTER.y - (departedOuter.y + departedOuter.h)) <= SPLIT_SEAM_TOLERANCE;
        if (!TOUCHES_ABOVE && !TOUCHES_BELOW)
            continue;

        partner      = T;
        partnerOuter = OUTER;
        partnerRes   = RES;
        ++matches;
    }

    if (matches != 1 || !partner)
        return;

    const double NEW_Y = std::min(partnerOuter.y, departedOuter.y);
    const double NEW_B = std::max(partnerOuter.y + partnerOuter.h, departedOuter.y + departedOuter.h);
    const CBox   UNION_OUTER{partnerOuter.x, NEW_Y, partnerOuter.w, std::max(1.0, NEW_B - NEW_Y)};
    const CBox   NEW_CLIENT = insetForReserved(UNION_OUTER, partnerRes);
    if (!fitsSizeHints(partner, NEW_CLIENT))
        return;

    setTargetGeom(NEW_CLIENT, partner);
    partner->window()->backend().setTiledEdges(tiledEdgesForBox(UNION_OUTER, AREA));
    partner->damageEntire();
    syncTiledRecord(partner, partnerRes, AREA);
}

void CDefaultFloatingAlgorithm::setTargetGeom(const CBox& geom, SP<ITarget> target) {
    const CBox PREV = target ? target->position() : CBox{};
    setPositionGlobal(target, geom);

    updateTarget(target);

    if (target && target->position() != PREV && !g_layoutManager->dragController()->target())
        postWindowGeom(target);
}

void CDefaultFloatingAlgorithm::updateTarget(SP<ITarget> t) {
    m_datas[t] = {.lastBox = t->position()};
}

CBox CDefaultFloatingAlgorithm::setPositionGlobal(SP<ITarget> t, const CBox& box) {
    CBox       b = box.copy();

    const auto MIN_HINT = t->minSize();
    const auto MAX_HINT = t->maxSize();
    if (MIN_HINT || MAX_HINT) {
        const Vector2D LO   = MIN_HINT.value_or(Vector2D{1, 1}).getComponentMax({1, 1});
        const Vector2D HI   = MAX_HINT.value_or(Math::VECTOR2D_MAX).getComponentMax(LO);
        const Vector2D SIZE = b.size().clamp(LO, HI);
        if (SIZE != b.size())
            b = CBox{b.middle() - SIZE / 2.0, SIZE};
    }

    if (!t->window() || !(t->window()->m_state & Desktop::View::WINDOW_STATE_PINNED)) {
        const auto   RESERVED = reservedExtents(t);
        const CBox   OUTER_B  = b.copy().addExtents(RESERVED);
        const double KX       = std::min(KEEP_ON_SCREEN_X, OUTER_B.w);
        const double KY       = std::min(KEEP_ON_SCREEN_Y, OUTER_B.h);

        const bool   REACHABLE = std::ranges::any_of(State::monitorState()->monitors(), [&](const auto& mon) {
            const CBox MON_AREA = mon->logicalBoxMinusReserved();
            return !MON_AREA.empty() && reachableIn(OUTER_B, MON_AREA, KX, KY);
        });

        if (const CBox AREA = m_parent->space()->workArea(true); !REACHABLE && !AREA.empty()) {
            const double MIN_X = AREA.x + KX - b.w;
            const double MAX_X = std::max(MIN_X, AREA.x + AREA.w - KX);
            const double MIN_Y = AREA.y + RESERVED.topLeft.y;
            const double MAX_Y = std::max(MIN_Y, AREA.y + AREA.h - KY);
            b.x                = std::clamp(b.x, MIN_X, MAX_X);
            b.y                = std::clamp(b.y, MIN_Y, MAX_Y);
        }
    }

    CBox        adjustedBox;

    static auto PFORCEONSCREEN = CConfigValue<Config::INTEGER>("misc:float_force_onscreen");
    switch (g_layoutManager->dragController()->target() == t ? 0 : *PFORCEONSCREEN) {
        // No no limits, we'll reach for the sky
        default:
        case 0: adjustedBox = b.copy(); break;

        // Must be partially visible
        case 1: adjustedBox = fitBoxInWorkArea(b, t, false); break;

        // Must be fully in-bounds
        case 2: adjustedBox = fitBoxInWorkArea(b, t, true); break;
    }

    t->setPositionGlobal(adjustedBox);
    return adjustedBox;
}
