#include "ANRManager.hpp"

#include "../debug/log/Logger.hpp"
#include "../macros.hpp"
#include "../desktop/state/WindowState.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../desktop/view/window/WindowPresentation.hpp"
#include "../eventLoop/EventLoopManager.hpp"
#include "../config/ConfigValue.hpp"
#include "../i18n/Engine.hpp"
#include "../event/EventBus.hpp"
#include "../ipc/s2/S2.hpp"
#include "../workspace/query/Query.hpp"

using namespace Hyprutils::OS;

using namespace ANR;

UP<CANRManager>& ANR::mgr() {
    static UP<CANRManager> p;
    return p;
}

static constexpr auto TIMER_TIMEOUT = std::chrono::milliseconds(1500);

CANRManager::CANRManager() {
    m_timer = makeShared<EventLoop::CEventLoopTimer>(std::nullopt, [this](SP<EventLoop::CEventLoopTimer> self, void* data) { onTick(); }, this);
    EventLoop::mgr()->addTimer(m_timer);

    m_active = true;

    m_listeners.windowOpen = Event::bus()->m_events.window.open.listen([this](PHLWINDOW window) {
        for (const auto& d : m_data) {
            // Window is ANR dialog
            if (d->isRunning() && d->dialogBox->getPID() == window->backend().pid())
                return;
        }

        auto data = dataFor(window);
        if (!data)
            data = m_data.emplace_back(makeShared<SANRData>(window));

        data->windows.emplace_back(SANRData::SWindowData{
            .window  = window,
            .pong    = window->backend().m_events.pong.listen([this, clientID = data->clientID] { onResponse(clientID); }),
            .destroy = window->m_events.destroy.listen([this, clientID = data->clientID] {
                const auto DATA = dataFor(clientID);
                if (!DATA)
                    return;

                std::erase_if(DATA->windows, [](const auto& data) { return !data.window; });
                if (DATA->windows.empty())
                    std::erase(m_data, DATA);
            }),
        });

        if (m_timer && !m_timer->armed())
            m_timer->updateTimeout(TIMER_TIMEOUT);
    });

    m_listeners.windowClose = Event::bus()->m_events.window.close.listen([this](PHLWINDOW window) {
        const auto DATA = dataFor(window);
        if (!DATA)
            return;

        // Kill the dialog and act as if we got a pong. If this client has more
        // windows, the dialog can reappear after they miss enough pings again.
        DATA->killDialog();
        if (DATA->emittedUnresponsive) {
            DATA->emittedUnresponsive = false;
            if (IPC::Socket2::sock())
                IPC::Socket2::sock()->postEvent({"windowresponsive", std::format("{},{}", DATA->lastUnresponsiveAddr, DATA->pid)});
            DATA->lastUnresponsiveAddr.clear();
        }
        DATA->missedResponses = 0;
        DATA->dialogSaidWait  = false;
        std::erase_if(DATA->windows, [&window](const auto& data) { return !data.window || data.window == window; });

        if (DATA->windows.empty())
            std::erase(m_data, DATA);

        if (m_data.empty() && m_timer)
            m_timer->updateTimeout(std::nullopt);
    });

    m_listeners.windowMinimize = Event::bus()->m_events.window.minimize.listen([this](PHLWINDOW, bool minimized) {
        if (!minimized && !m_data.empty() && m_timer && !m_timer->armed())
            m_timer->updateTimeout(TIMER_TIMEOUT);
    });
}

void CANRManager::onTick() {
    static auto PENABLEANR    = CConfigValue<Config::BOOL>("misc:enable_anr_dialog");
    static auto PANRTHRESHOLD = CConfigValue<Config::INTEGER>("misc:anr_missed_pings");

    bool        anyActive = false;
    for (auto& data : m_data) {
        PHLWINDOW firstWindow;
        int       count = 0;
        for (const auto& w : Desktop::windowState()->windows()) {
            if (!w->mapped() || w->isMinimized())
                continue;

            if (!data->fitsWindow(w))
                continue;

            count++;
            if (!firstWindow)
                firstWindow = w;
        }

        if (count == 0)
            continue;

        anyActive = true;

        if (data->missedResponses >= *PANRTHRESHOLD) {
            if (!data->emittedUnresponsive) {
                data->emittedUnresponsive  = true;
                data->lastUnresponsiveAddr = std::format("{:x}", rc<uintptr_t>(firstWindow.get()));

                if (IPC::Socket2::sock())
                    IPC::Socket2::sock()->postEvent(
                        {"windowunresponsive",
                         std::format("{},{},{},{}", data->lastUnresponsiveAddr, data->pid, firstWindow->metadata().appID(), firstWindow->metadata().title())});

                for (const auto& w : Desktop::windowState()->windows()) {
                    if (!w->mapped() || !data->fitsWindow(w))
                        continue;

                    w->presentation().setNotResponding(true);
                }
            }

            if (*PENABLEANR && !data->isRunning() && !data->dialogSaidWait && CAsyncDialogBox::isDialogBinaryAvailable())
                data->runDialog(firstWindow->metadata().title(), firstWindow->metadata().appID(), data->pid);
        } else if (data->isRunning())
            data->killDialog();

        if (data->missedResponses == 0)
            data->dialogSaidWait = false;

        data->missedResponses++;

        data->ping();
    }

    if (m_timer)
        m_timer->updateTimeout(anyActive ? std::optional<Time::steady_dur>{TIMER_TIMEOUT} : std::nullopt);
}

void CANRManager::onResponse(Desktop::View::SBackendClientID clientID) {
    const auto DATA = dataFor(clientID);

    if (!DATA)
        return;

    onResponse(DATA);
}

void CANRManager::onResponse(SP<CANRManager::SANRData> data) {
    data->missedResponses = 0;
    if (data->isRunning())
        data->killDialog();

    if (data->emittedUnresponsive) {
        data->emittedUnresponsive = false;
        if (IPC::Socket2::sock())
            IPC::Socket2::sock()->postEvent({"windowresponsive", std::format("{},{}", data->lastUnresponsiveAddr, data->pid)});
        data->lastUnresponsiveAddr.clear();

        for (const auto& w : Desktop::windowState()->windows()) {
            if (!w->mapped() || !data->fitsWindow(w))
                continue;

            w->presentation().setNotResponding(false);
        }
    }
}

bool CANRManager::isNotResponding(PHLWINDOW pWindow) {
    const auto DATA = dataFor(pWindow);

    if (!DATA)
        return false;

    return isNotResponding(DATA);
}

bool CANRManager::isNotResponding(SP<CANRManager::SANRData> data) {
    static auto PANRTHRESHOLD = CConfigValue<Config::INTEGER>("misc:anr_missed_pings");
    return data->missedResponses >= *PANRTHRESHOLD;
}

SP<CANRManager::SANRData> CANRManager::dataFor(PHLWINDOW pWindow) {
    return pWindow ? dataFor(pWindow->backend().clientID()) : nullptr;
}

SP<CANRManager::SANRData> CANRManager::dataFor(Desktop::View::SBackendClientID clientID) {
    auto it = std::ranges::find_if(m_data, [clientID](const auto& data) { return data->clientID == clientID; });
    return it == m_data.end() ? nullptr : *it;
}

CANRManager::SANRData::SANRData(PHLWINDOW pWindow) : clientID(pWindow->backend().clientID()), pid(pWindow->backend().pid()) {
    ;
}

CANRManager::SANRData::~SANRData() {
    if (dialogBox && dialogBox->isRunning())
        killDialog();
}

void CANRManager::SANRData::runDialog(const std::string& appName, const std::string appClass, pid_t dialogWmPID) {
    if (dialogBox && dialogBox->isRunning())
        killDialog();

    const auto OPTION_TERMINATE_STR = I18n::i18nEngine()->localize(I18n::TXT_KEY_ANR_OPTION_TERMINATE, {});
    const auto OPTION_WAIT_STR      = I18n::i18nEngine()->localize(I18n::TXT_KEY_ANR_OPTION_WAIT, {});
    const auto OPTIONS              = std::vector{OPTION_TERMINATE_STR, OPTION_WAIT_STR};
    const auto CLASS_STR            = appClass.empty() ? I18n::i18nEngine()->localize(I18n::TXT_KEY_ANR_PROP_UNKNOWN, {}) : appClass;
    const auto TITLE_STR            = appName.empty() ? I18n::i18nEngine()->localize(I18n::TXT_KEY_ANR_PROP_UNKNOWN, {}) : appName;
    const auto DESCRIPTION_STR      = I18n::i18nEngine()->localize(I18n::TXT_KEY_ANR_CONTENT, {{"title", TITLE_STR}, {"class", CLASS_STR}});

    const auto DIALOG_APP = !appClass.empty() ? appClass : TITLE_STR;
    dialogBox             = CAsyncDialogBox::create(I18n::i18nEngine()->localize(I18n::TXT_KEY_ANR_TITLE, {}), DESCRIPTION_STR, OPTIONS,
                                                    SAsyncDialogMetadata{
                                                        .kind    = "anr",
                                                        .appName = DIALOG_APP,
                                                    });

    if (!dialogBox)
        return;

    for (const auto& w : Desktop::windowState()->windows()) {
        if (!w->mapped())
            continue;

        if (!fitsWindow(w))
            continue;

        if (w->m_workspace)
            dialogBox->setExecRule(std::format("workspace {} silent", Workspace::selector(*w->m_workspace)));

        break;
    }

    auto promise = dialogBox->open();
    if (!promise) {
        LOG(Log::ERR, "CANRManager::SANRData::runDialog: failed to open dialog");
        dialogBox.reset();
        return;
    }

    promise->then([dialogWmPID, this, OPTION_TERMINATE_STR, OPTION_WAIT_STR](SP<CPromiseResult<std::string>> r) {
        if (r->hasError()) {
            LOG(Log::ERR, "CANRManager::SANRData::runDialog: error spawning dialog");
            return;
        }

        const auto& result = r->result();

        if (result.starts_with(OPTION_TERMINATE_STR))
            ::kill(dialogWmPID, SIGKILL);
        else if (result.starts_with(OPTION_WAIT_STR))
            dialogSaidWait = true;
        else
            LOG(Log::ERR, "CANRManager::SANRData::runDialog: lambda: unrecognized result: {}", result);
    });
}

bool CANRManager::SANRData::isRunning() {
    return dialogBox && dialogBox->isRunning();
}

void CANRManager::SANRData::killDialog() {
    if (!dialogBox)
        return;

    dialogBox->kill();
    dialogBox = nullptr;
}

bool CANRManager::SANRData::fitsWindow(PHLWINDOW pWindow) const {
    return pWindow && pWindow->backend().clientID() == clientID;
}

void CANRManager::SANRData::ping() {
    for (const auto& data : windows) {
        const auto WINDOW = data.window.lock();
        if (!WINDOW || !WINDOW->backend().valid() || !WINDOW->mapped())
            continue;

        WINDOW->backend().ping();
        return;
    }
}
