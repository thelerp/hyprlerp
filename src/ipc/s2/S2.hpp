#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "../../helpers/memory/Memory.hpp"
#include "../../helpers/memory/ManagerRegistry.hpp"
#include "../../helpers/signal/Signal.hpp"

namespace IPC::Socket2 {
    struct SEvent {
        std::string event;
        std::string data;
    };

    class IImplementation;

    class CSocket2 : public Core::Manager<> {
      public:
        CSocket2();
        ~CSocket2();

        void postEvent(SEvent&& event);
        void flushPending();

      private:
        struct SPendingEvent {
            std::string key;
            std::string formatted;
        };

        UP<IImplementation>                          m_impl;
        CHyprSignalListener                          m_submapListener;
        std::vector<SPendingEvent>                   m_pending;
        std::unordered_map<std::string, std::string> m_lastDelivered;
        uint64_t                                     m_flushSeq = 0;
    };

    UP<CSocket2>& sock();
};