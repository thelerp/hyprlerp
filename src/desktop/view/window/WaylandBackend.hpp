#pragma once

#include "WindowBackend.hpp"
#include "../types/ClientMappable.hpp"

class CXDGSurfaceResource;

namespace EventLoop {
    struct SEventLoopDoLaterLock;
}

namespace Desktop::View {
    class CWaylandBackend final : public IWindowBackend, public IClientMappable {
      public:
        CWaylandBackend(SP<CXDGSurfaceResource> resource);
        ~CWaylandBackend() override;

        bool                   valid() const override;
        bool                   isMapped() const override;
        eBackendType           type() const override;
        pid_t                  pid() const override;
        SP<CWLSurfaceResource> surface() const override;
        PHLWINDOW              parent() const override;
        SBackendClientID       clientID() const override;

        bool                   initialCommit() const override;
        bool                   clientDecorated() const override;
        bool                   hasPendingResize() const override;
        bool                   lastCommitWasPendingResize() const override;
        void                   syncCommittedClientSize(const Vector2D& size) override;
        SClientGeometry        geometry() const override;
        SGeometryHints         geometryHints(eBackendState state) const override;
        SBackendMetadata       metadata() const override;
        SBackendTraits         traits() const override;
        double                 surfaceScale() const override;
        Vector2D               reportedSize() const override;

        CBox                   clientToLogical(const CBox& box, PHLMONITOR preferredMonitor) const override;
        CBox                   logicalToClient(const CBox& box, PHLMONITOR preferredMonitor) const override;
        Vector2D               surfaceLocalToBuffer(const Vector2D& local) const override;
        Vector2D               bufferToSurfaceLocal(const Vector2D& buffer) const override;
        Vector2D               globalToBuffer(const Vector2D& pos, const Vector2D& origin) const override;

        void                   configure(const CBox& logicalBox, PHLMONITOR preferredMonitor, bool force = false) override;
        void                   acknowledgeConfigure(const CBox& clientBox) override;
        void                   setActive(bool active) override;
        void                   setFullscreen(bool fullscreen) override;
        void                   setMaximized(bool maximized) override;
        void                   setTiled(bool tiled) override;
        void                   setTiledEdges(uint8_t edges) override;
        uint8_t                tiledEdges() const override;
        void                   setResizing(bool resizing) override;
        bool                   setSuspended(bool suspended) override;
        void                   setMinimized(bool minimized) override;
        void                   restackToTop() override;
        void                   close() override;
        void                   ping() override;
        void                   flushConfigure();

      private:
        struct SPendingConfigure {
            std::optional<Vector2D> size;
            std::optional<bool>     active;
            std::optional<bool>     fullscreen;
            std::optional<bool>     maximized;
            std::optional<uint8_t>  tiledEdges;
            std::optional<bool>     resizing;
            std::optional<bool>     suspended;

            bool                    empty() const {
                return !size && !active && !fullscreen && !maximized && !tiledEdges && !resizing && !suspended;
            }
            void clear() {
                *this = {};
            }
        };

        void                                 attach(PHLWINDOWREF window) override;
        void                                 scheduleOrFlushConfigure();
        void                                 updateGeometry(bool emitEvent);
        void                                 updateGeometryHints();
        void                                 updateMetadata(bool emitEvent);
        void                                 updateTraits(bool emitEvent);
        void                                 onAck(uint32_t serial);

        WP<CXDGSurfaceResource>              m_resource;
        WP<CWLSurfaceResource>               m_surface;
        PHLWINDOWREF                         m_window;

        pid_t                                m_pid = -1;
        SBackendClientID                     m_clientID;
        bool                                 m_destroyed                    = false;
        bool                                 m_mapped                       = false;
        bool                                 m_initialCommit                = true;
        bool                                 m_awaitingCommitAfterResizeAck = false;
        bool                                 m_lastCommitWasPendingResize   = false;
        uint8_t                              m_tiledEdges                   = TILED_EDGE_NONE;

        SClientGeometry                      m_geometry;
        SGeometryHints                       m_currentGeometryHints;
        SGeometryHints                       m_pendingGeometryHints;
        SBackendMetadata                     m_metadata;
        SBackendTraits                       m_traits;
        Vector2D                             m_reportedSize;
        std::optional<Vector2D>              m_pendingReportedSize;

        CWindowConfigureAckTracker           m_configureAcks;
        SPendingConfigure                    m_pendingConfigure;
        UP<EventLoop::SEventLoopDoLaterLock> m_configureFlushLock;

        struct {
            CHyprSignalListener map;
            CHyprSignalListener unmap;
            CHyprSignalListener commit;
            CHyprSignalListener destroy;
            CHyprSignalListener ack;
            CHyprSignalListener metadata;
            CHyprSignalListener state;
            CHyprSignalListener sizeLimits;
            CHyprSignalListener move;
            CHyprSignalListener resize;
            CHyprSignalListener pong;
            CHyprSignalListener newPopup;
        } m_listeners;
    };
}
