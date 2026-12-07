#include "FloatingInternal.hpp"

#include "../../../../managers/eventLoop/EventLoopManager.hpp"
#include "../../../../managers/eventLoop/EventLoopTimer.hpp"

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <string>
#include <unistd.h>
#include <unordered_map>

using namespace Layout;
using namespace Layout::Floating;
using namespace Layout::Floating::Detail;
namespace fs = std::filesystem;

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

        if (!flushTimer || timerManager != g_pEventLoopManager.get() || flushTimer.strongRef() <= 1) {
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

static void pruneSavedFloatingBoxesImpl() {
    std::erase_if(savedFloatingBoxes(), [](const auto& kv) { return kv.first.expired(); });
}

static void saveFloatingBoxImpl(const SP<ITarget>& target, const CBox& localBox) {
    if (!target || localBox.w <= MIN_FLOATING_DIM || localBox.h <= MIN_FLOATING_DIM)
        return;

    pruneSavedFloatingBoxes();
    savedFloatingBoxes()[target] = localBox;
}

static std::optional<CBox> takeSavedFloatingBoxImpl(const SP<ITarget>& target) {
    pruneSavedFloatingBoxes();
    auto&      boxes = savedFloatingBoxes();
    const auto IT    = boxes.find(target);
    if (IT == boxes.end())
        return std::nullopt;

    const CBox BOX = IT->second;
    boxes.erase(IT);
    return BOX;
}


namespace Layout::Floating::Detail {
    std::optional<Vector2D> readRememberedSize(const std::string& app) {
        return rememberedSizeStore().read(app);
    }

    void recordRememberedSize(const std::string& app, const Vector2D& size) {
        rememberedSizeStore().record(app, size);
    }

    void flushRememberedSizes() {
        rememberedSizeStore().flush();
    }

    void saveFloatingBox(const SP<ITarget>& target, const CBox& localBox) {
        saveFloatingBoxImpl(target, localBox);
    }

    std::optional<CBox> takeSavedFloatingBox(const SP<ITarget>& target) {
        return takeSavedFloatingBoxImpl(target);
    }

    void pruneSavedFloatingBoxes() {
        pruneSavedFloatingBoxesImpl();
    }
}
