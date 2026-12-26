#include "AsyncDialogBox.hpp"
#include "./fs/FsUtils.hpp"
#include <csignal>
#include <algorithm>
#include <sys/stat.h>
#include <unistd.h>
#include <hyprutils/string/String.hpp>
#include "../config/ConfigManager.hpp"
#include "../config/ConfigValue.hpp"
#include "../eventLoop/EventLoopManager.hpp"
#include "../desktop/rule/windowRule/WindowRule.hpp"
#include "../desktop/rule/Engine.hpp"

using namespace Hyprutils::OS;

static constexpr const char*                              DEFAULT_DIALOG_BINARY = "lerp-dialog";
static std::vector<std::pair<pid_t, WP<CAsyncDialogBox>>> asyncDialogBoxes;

bool                                                      CAsyncDialogBox::executableExists(const std::string& exe) {
    if (exe.empty())
        return false;

    if (exe.contains('/')) {
        if (!exe.starts_with('/'))
            return false;

        struct stat st{};
        if (::stat(exe.c_str(), &st) != 0)
            return false;

        return S_ISREG(st.st_mode) && ::access(exe.c_str(), X_OK) == 0;
    }

    return NFsUtils::executableExistsInPath(exe);
}

std::string CAsyncDialogBox::configuredDialogBinary() {
    if (!Config::mgr())
        return DEFAULT_DIALOG_BINARY;

    static auto PDIALOGBIN = CConfigValue<Config::STRING>("misc:dialog_binary");
    if (!PDIALOGBIN.good())
        return DEFAULT_DIALOG_BINARY;

    const auto BIN = Hyprutils::String::trim(*PDIALOGBIN);
    return BIN.empty() ? DEFAULT_DIALOG_BINARY : BIN;
}

bool CAsyncDialogBox::isDialogBinaryAvailable() {
    return executableExists(configuredDialogBinary());
}

std::vector<std::string> CAsyncDialogBox::buildDialogArgs(const std::string& title, const std::string& description, const std::vector<std::string>& buttons,
                                                          const SAsyncDialogMetadata& metadata) {
    std::string buttonsString;
    for (const auto& b : buttons) {
        buttonsString += std::format("{};", b);
    }
    if (!buttonsString.empty())
        buttonsString.pop_back();

    std::vector<std::string> args = {"--title", title, "--text", description, "--buttons", buttonsString};

    if (!metadata.kind.empty()) {
        args.emplace_back("--kind");
        args.emplace_back(metadata.kind);
    }
    if (!metadata.appName.empty()) {
        args.emplace_back("--app");
        args.emplace_back(metadata.appName);
    }
    if (!metadata.hint.empty()) {
        args.emplace_back("--hint");
        args.emplace_back(metadata.hint);
    }

    return args;
}

//
SP<CAsyncDialogBox> CAsyncDialogBox::create(const std::string& title, const std::string& description, std::vector<std::string> buttons, SAsyncDialogMetadata metadata) {
    const auto BINARY = configuredDialogBinary();
    if (!executableExists(BINARY)) {
        LOG(Log::ERR, "CAsyncDialogBox: cannot create, dialog binary '{}' not found", BINARY);
        return nullptr;
    }

    auto dialog = SP<CAsyncDialogBox>(new CAsyncDialogBox(BINARY, title, description, std::move(buttons), std::move(metadata)));

    dialog->m_selfWeakReference = dialog;

    return dialog;
}

bool CAsyncDialogBox::isAsyncDialogBox(pid_t pid) {
    return std::ranges::find_if(asyncDialogBoxes, [pid](const auto& e) { return e.first == pid; }) != asyncDialogBoxes.end();
}

bool CAsyncDialogBox::isPriorityDialogBox(pid_t pid) {
    for (const auto& [p, db] : asyncDialogBoxes) {
        if (p != pid)
            continue;

        return db && db->m_priority;
    }

    return false;
}

CAsyncDialogBox::CAsyncDialogBox(std::string binary, const std::string& title, const std::string& description, std::vector<std::string> buttons, SAsyncDialogMetadata metadata) :
    m_binary(std::move(binary)), m_title(title), m_description(description), m_buttons(std::move(buttons)), m_metadata(std::move(metadata)) {
    ;
}

static int onFdWrite(int fd, uint32_t mask, void* data) {
    auto box = sc<CAsyncDialogBox*>(data);

    // lock the box to prevent a UAF
    auto lock = box->lockSelf();

    box->onWrite(fd, mask);

    return 0;
}

void CAsyncDialogBox::onWrite(int fd, uint32_t mask) {
    if (mask & WL_EVENT_READABLE) {
        std::array<char, 1024> buf;
        int                    ret = 0;

        // make the FD nonblock for a moment
        // TODO: can we avoid this without risking a blocking read()?
        int fdFlags = fcntl(fd, F_GETFL, 0);
        if (fcntl(fd, F_SETFL, fdFlags | O_NONBLOCK) < 0) {
            LOG(Log::ERR, "CAsyncDialogBox::onWrite: fcntl 1 failed!");
            return;
        }

        while ((ret = read(m_pipeReadFd.get(), buf.data(), 1023)) > 0) {
            m_stdout += std::string_view{(buf.data()), sc<size_t>(ret)};
        }

        // restore the flags (otherwise libwayland won't give us a hangup)
        if (fcntl(fd, F_SETFL, fdFlags) < 0) {
            LOG(Log::ERR, "CAsyncDialogBox::onWrite: fcntl 2 failed!");
            return;
        }
    }

    if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
        LOG(Log::DEBUG, "CAsyncDialogBox: dialog {:x} hung up, closed.", rc<uintptr_t>(this));

        std::erase_if(asyncDialogBoxes, [this](const auto& e) { return e.first == m_dialogPid; });

        wl_event_source_remove(m_readEventSource);
        m_readEventSource = nullptr;
        m_dialogPid       = -1;
        m_pipeReadFd.reset();

        auto resolver = std::move(m_promiseResolver);
        if (resolver)
            resolver->resolve(m_stdout);

        m_selfReference.reset();
        return;
    }
}

SP<CPromise<std::string>> CAsyncDialogBox::open() {
    CProcess proc(m_binary, buildDialogArgs(m_title, m_description, m_buttons, m_metadata));

    int      outPipe[2];
    if (pipe(outPipe)) {
        LOG(Log::ERR, "CAsyncDialogBox::open: failed to pipe()");
        return nullptr;
    }

    CFileDescriptor pipeReadFd(outPipe[0]);
    CFileDescriptor pipeWriteFd(outPipe[1]);

    proc.setStdoutFD(pipeWriteFd.get());

    m_readEventSource = wl_event_loop_add_fd(EventLoop::mgr()->m_wayland.loop, pipeReadFd.get(), WL_EVENT_READABLE, ::onFdWrite, this);

    if (!m_readEventSource) {
        LOG(Log::ERR, "CAsyncDialogBox::open: failed to add read fd to loop");
        return nullptr;
    }

    m_pipeReadFd    = std::move(pipeReadFd);
    m_selfReference = m_selfWeakReference.lock();

    if (!m_execRuleToken.empty())
        proc.addEnv(Desktop::Rule::EXEC_RULE_ENV_NAME, m_execRuleToken);

    if (!proc.runAsync()) {
        LOG(Log::ERR, "CAsyncDialogBox::open: failed to run async");
        wl_event_source_remove(m_readEventSource);
        m_readEventSource = nullptr;
        m_selfReference.reset();
        m_pipeReadFd.reset();
        return nullptr;
    }

    m_dialogPid = proc.pid();
    asyncDialogBoxes.emplace_back(m_dialogPid, m_selfWeakReference);

    // close the write fd, only the dialog owns it now
    pipeWriteFd.reset();

    auto promise = CPromise<std::string>::make([this](SP<CPromiseResolver<std::string>> r) { m_promiseResolver = r; });

    return promise;
}

void CAsyncDialogBox::kill() {
    if (m_dialogPid <= 0)
        return;

    ::kill(m_dialogPid, SIGKILL);
}

bool CAsyncDialogBox::isRunning() const {
    return m_readEventSource;
}

pid_t CAsyncDialogBox::getPID() const {
    return m_dialogPid;
}

SP<CAsyncDialogBox> CAsyncDialogBox::lockSelf() {
    return m_selfWeakReference.lock();
}

void CAsyncDialogBox::setExecRule(std::string&& s) {
    auto rule = Desktop::Rule::CWindowRule::buildFromExecString(std::move(s));
    if (!rule) {
        LOG(Log::ERR, "CAsyncDialogBox: failed to parse exec rule: {}", rule.error());
        return;
    }

    m_execRuleToken = (*rule)->execToken();
    Desktop::Rule::ruleEngine()->registerRule(std::move(*rule));
}
