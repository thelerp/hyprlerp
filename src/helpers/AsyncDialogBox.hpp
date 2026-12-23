#pragma once

#include "../macros.hpp"
#include "./memory/Memory.hpp"
#include "./defer/Promise.hpp"

#include <string>
#include <vector>
#include <functional>

#include <hyprutils/os/Process.hpp>
#include <hyprutils/os/FileDescriptor.hpp>

struct wl_event_source;

struct SAsyncDialogMetadata {
    std::string kind;
    std::string appName;
    std::string hint;
};

class CAsyncDialogBox {
  public:
    static SP<CAsyncDialogBox>      create(const std::string& title, const std::string& description, std::vector<std::string> buttons, SAsyncDialogMetadata metadata = {});
    static std::vector<std::string> buildDialogArgs(const std::string& title, const std::string& description, const std::vector<std::string>& buttons,
                                                    const SAsyncDialogMetadata& metadata = {});
    static std::string              configuredDialogBinary();
    static bool                     executableExists(const std::string& exe);
    static bool                     isDialogBinaryAvailable();
    static bool                     isAsyncDialogBox(pid_t pid);
    static bool                     isPriorityDialogBox(pid_t pid);

    CAsyncDialogBox(const CAsyncDialogBox&)                     = delete;
    CAsyncDialogBox(CAsyncDialogBox&&)                          = delete;
    CAsyncDialogBox&          operator=(const CAsyncDialogBox&) = delete;
    CAsyncDialogBox&          operator=(CAsyncDialogBox&&)      = delete;

    SP<CPromise<std::string>> open();
    void                      kill();
    bool                      isRunning() const;
    pid_t                     getPID() const;
    void                      setExecRule(std::string&& s);

    SP<CAsyncDialogBox>       lockSelf();

    // focus priority, only permission popups
    bool m_priority = false;

    void onWrite(int fd, uint32_t mask);

  private:
    CAsyncDialogBox(std::string binary, const std::string& title, const std::string& description, std::vector<std::string> buttons, SAsyncDialogMetadata metadata);

    pid_t                             m_dialogPid       = 0;
    wl_event_source*                  m_readEventSource = nullptr;
    Hyprutils::OS::CFileDescriptor    m_pipeReadFd;
    std::string                       m_stdout        = "";
    std::string                       m_execRuleToken = "";

    const std::string                 m_binary;
    const std::string                 m_title;
    const std::string                 m_description;
    const std::vector<std::string>    m_buttons;
    const SAsyncDialogMetadata        m_metadata;

    SP<CPromiseResolver<std::string>> m_promiseResolver;

    // WARNING: cyclic reference. This will be removed once the event source is removed to avoid dangling pointers
    SP<CAsyncDialogBox> m_selfReference;
    WP<CAsyncDialogBox> m_selfWeakReference;
};
