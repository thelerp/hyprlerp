#pragma once

#include "Impl.hpp"

#include "../../helpers/memory/Memory.hpp"

#include <hyprutils/os/FileDescriptor.hpp>
#include <wayland-server-core.h>

#include <deque>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace IPC::Socket2 {
    class CUnixPeer : public IClient {
      public:
        CUnixPeer(Hyprutils::OS::CFileDescriptor&& fd, void* parent);
        virtual ~CUnixPeer();

        virtual size_t id() const override;

        bool           good() const;
        bool           flush();
        bool           onReadable();
        size_t         queueSize() const;
        size_t         queuedBytes() const;
        bool           acceptsEvent(std::string_view eventName) const;
        bool           addEvent(const SP<std::string>&);

      private:
        struct SStringHash {
            using is_transparent = void;

            size_t operator()(std::string_view sv) const noexcept {
                return std::hash<std::string_view>{}(sv);
            }
            size_t operator()(const std::string& s) const noexcept {
                return std::hash<std::string_view>{}(s);
            }
        };

        void                                                          updateEventMask();
        void                                                          applyFilterLine(std::string_view line);

        Hyprutils::OS::CFileDescriptor                                m_fd;
        std::deque<SP<std::string>>                                   m_events;
        wl_event_source*                                              m_eventSource = nullptr;
        size_t                                                        m_writeOffset = 0;
        size_t                                                        m_queuedBytes = 0;
        uint32_t                                                      m_eventMask   = WL_EVENT_READABLE;
        bool                                                          m_readClosed  = false;
        std::string                                                   m_readBuf;
        std::unordered_set<std::string, SStringHash, std::equal_to<>> m_filterSet;
        bool                                                          m_filterActive = false;
    };

    class CUnixImpl : public IImplementation {
      public:
        CUnixImpl();
        virtual ~CUnixImpl();

        virtual bool send(std::string&& x) override;

        int          onServerEvent(int fd, uint32_t mask);
        int          onClientEvent(int fd, uint32_t mask);

      private:
        void                           removeByFd(int fd);
        SP<CUnixPeer>                  findByFd(int fd) const;

        Hyprutils::OS::CFileDescriptor m_socket;
        wl_event_source*               m_eventSource = nullptr;
        std::string                    m_socketPath;

        std::vector<SP<CUnixPeer>>     m_peers;
    };
};