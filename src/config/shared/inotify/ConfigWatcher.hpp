#pragma once
#include "../../../helpers/memory/Memory.hpp"
#include <chrono>
#include <vector>
#include <string>
#include <functional>
#include <hyprutils/os/FileDescriptor.hpp>
#include "../../../helpers/memory/ManagerRegistry.hpp"

namespace EventLoop {
    class CEventLoopTimer;
}

namespace Config {
    class CConfigWatcher : public Core::Manager<> {
      public:
        CConfigWatcher();
        ~CConfigWatcher();

        struct SConfigWatchEvent {
            std::string file;
        };

        void                            update();

        Hyprutils::OS::CFileDescriptor& getInotifyFD();
        void                            setWatchList(const std::vector<std::string>& paths);
        void                            setOnChange(const std::function<void(const SConfigWatchEvent&)>& fn);
        void                            setDebounceDelay(std::chrono::milliseconds delay);
        void                            onInotifyEvent();

      private:
        struct SInotifyWatch {
            int         wd = -1;
            std::string file;
        };

        void                                          flushPendingEvents();

        std::function<void(const SConfigWatchEvent&)> m_watchCallback;
        std::vector<SInotifyWatch>                    m_watches;
        Hyprutils::OS::CFileDescriptor                m_inotifyFd;
        SP<EventLoop::CEventLoopTimer>                m_debounceTimer;
        std::vector<std::string>                      m_pendingFiles;
        std::chrono::milliseconds                     m_debounceDelay{50};
    };

    UP<CConfigWatcher>& watcher();
}
