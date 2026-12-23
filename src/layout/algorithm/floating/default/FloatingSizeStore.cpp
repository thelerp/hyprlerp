#include "FloatingInternal.hpp"
#include "FloatingSizeStore.hpp"

#include "../../../../eventLoop/EventLoopManager.hpp"
#include "../../../../eventLoop/EventLoopTimer.hpp"

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <list>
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
    struct SCacheEntry {
        std::optional<Vector2D>          value;
        std::list<std::string>::iterator lruIt;
    };

    void putCache(const std::string& key, const std::optional<Vector2D>& value) {
        if (const auto IT = cache.find(key); IT != cache.end()) {
            IT->second.value = value;
            lruOrder.splice(lruOrder.begin(), lruOrder, IT->second.lruIt);
            return;
        }

        if (cache.size() >= REMEMBERED_SIZE_CACHE_CAPACITY && !lruOrder.empty()) {
            cache.erase(lruOrder.back());
            lruOrder.pop_back();
        }

        lruOrder.push_front(key);
        cache.emplace(key, SCacheEntry{.value = value, .lruIt = lruOrder.begin()});
    }

    std::optional<Vector2D> read(const std::string& app) {
        if (const auto IT = pending.find(app); IT != pending.end())
            return IT->second;

        const auto PATH = sizeFile(app);
        if (!PATH)
            return std::nullopt;

        const std::string KEY = PATH->string();
        if (const auto IT = cache.find(KEY); IT != cache.end()) {
            lruOrder.splice(lruOrder.begin(), lruOrder, IT->second.lruIt);
            return IT->second.value;
        }

        double                  w = 0.0;
        double                  h = 0.0;
        std::ifstream           in(*PATH);
        std::optional<Vector2D> result;
        if ((in >> w >> h) && isValidRememberedSize({w, h}))
            result = Vector2D{w, h};

        putCache(KEY, result);
        return result;
    }

    void record(const std::string& app, const Vector2D& size) {
        const auto PATH = sizeFile(app);
        if (!isValidRememberedSize(size) || !PATH)
            return;

        pending[app] = size;
        putCache(PATH->string(), size);

        if (!EventLoop::mgr()) {
            flush();
            return;
        }

        if (!flushTimer || timerManager != EventLoop::mgr().get() || flushTimer.strongRef() <= 1) {
            timerManager = EventLoop::mgr().get();
            flushTimer   = makeShared<EventLoop::CEventLoopTimer>(std::nullopt, [this](SP<EventLoop::CEventLoopTimer>, void*) { flush(); }, nullptr);
            EventLoop::mgr()->addTimer(flushTimer);
        }

        flushTimer->updateTimeout(std::chrono::milliseconds(REMEMBER_DEBOUNCE_MS));
    }

    void clearCache() {
        cache.clear();
        lruOrder.clear();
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

    std::unordered_map<std::string, Vector2D>    pending;
    std::unordered_map<std::string, SCacheEntry> cache;
    std::list<std::string>                       lruOrder;
    SP<EventLoop::CEventLoopTimer>               flushTimer;
    EventLoop::CEventLoopManager*                timerManager = nullptr;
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

    void clearRememberedSizeCache() {
        rememberedSizeStore().clearCache();
    }

    size_t rememberedSizeCacheSize() {
        return rememberedSizeStore().cache.size();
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
