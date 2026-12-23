#include "Unix.hpp"

#include "../../Compositor.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>
#include <cstring>
using namespace Hyprutils::OS;

using namespace IPC;
using namespace IPC::Socket2;

static constexpr size_t MAX_PEERS             = 128;
static constexpr size_t MAX_QUEUED_BYTES      = 256 * 1024;
static constexpr size_t MAX_QUEUED_EVENTS     = 512;
static constexpr size_t MAX_FILTER_LINE_BYTES = 1024;
static constexpr size_t MAX_FILTER_EVENTS     = 64;

static std::string_view trimAscii(std::string_view sv) {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r'))
        sv.remove_prefix(1);
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r'))
        sv.remove_suffix(1);
    return sv;
}

static std::string_view extractEventName(std::string_view formatted) {
    const auto sep = formatted.find(">>");
    if (sep == std::string_view::npos)
        return {};
    return formatted.substr(0, sep);
}

static int onClientEvent(int fd, uint32_t mask, void* data) {
    return rc<CUnixImpl*>(data)->onClientEvent(fd, mask);
}

static int onServerEvent(int fd, uint32_t mask, void* data) {
    return rc<CUnixImpl*>(data)->onServerEvent(fd, mask);
}

CUnixPeer::CUnixPeer(Hyprutils::OS::CFileDescriptor&& fd, void* parent) :
    m_fd(std::move(fd)), m_eventSource(wl_event_loop_add_fd(Core::compositor()->m_wlEventLoop, m_fd.get(), WL_EVENT_READABLE, onClientEvent, parent)) {
    ;
}

CUnixPeer::~CUnixPeer() {
    if (m_eventSource)
        wl_event_source_remove(m_eventSource);
}

size_t CUnixPeer::id() const {
    return m_fd.isValid() ? sc<size_t>(m_fd.get()) : sc<size_t>(0);
}

bool CUnixPeer::good() const {
    return m_fd.isValid() && m_eventSource;
}

void CUnixPeer::updateEventMask() {
    if (!m_eventSource)
        return;

    const uint32_t mask = (m_readClosed ? 0U : sc<uint32_t>(WL_EVENT_READABLE)) | (m_events.empty() ? 0U : sc<uint32_t>(WL_EVENT_WRITABLE));
    if (mask == m_eventMask)
        return;

    m_eventMask = mask;
    wl_event_source_fd_update(m_eventSource, mask);
}

void CUnixPeer::applyFilterLine(std::string_view line) {
    line = trimAscii(line);
    if (!line.starts_with("filter:"))
        return;

    const auto spec = trimAscii(line.substr(7));
    if (spec.empty() || spec == "*") {
        m_filterSet.clear();
        m_filterActive = false;
        return;
    }

    std::unordered_set<std::string, SStringHash, std::equal_to<>> nextSet;
    size_t                                                        pos = 0;
    while (pos <= spec.size()) {
        const auto nextComma = spec.find(',', pos);
        const auto token     = trimAscii(nextComma == std::string_view::npos ? spec.substr(pos) : spec.substr(pos, nextComma - pos));

        if (token == "*") {
            m_filterSet.clear();
            m_filterActive = false;
            return;
        }

        if (!token.empty() && nextSet.size() < MAX_FILTER_EVENTS)
            nextSet.emplace(token);

        if (nextComma == std::string_view::npos)
            break;
        pos = nextComma + 1;
    }

    m_filterSet    = std::move(nextSet);
    m_filterActive = !m_filterSet.empty();
}

bool CUnixPeer::onReadable() {
    constexpr size_t      MAX_READ_BYTES_PER_DISPATCH = 4096;
    constexpr size_t      MAX_LINES_PER_DISPATCH      = 8;
    std::array<char, 512> buf{};
    size_t                bytesReadThisDispatch = 0;
    size_t                linesThisDispatch     = 0;

    while (bytesReadThisDispatch < MAX_READ_BYTES_PER_DISPATCH && linesThisDispatch < MAX_LINES_PER_DISPATCH) {
        const size_t  toRead = std::min(buf.size(), MAX_READ_BYTES_PER_DISPATCH - bytesReadThisDispatch);
        const ssize_t n      = read(m_fd.get(), buf.data(), toRead);
        if (n > 0) {
            bytesReadThisDispatch += sc<size_t>(n);
            m_readBuf.append(buf.data(), sc<size_t>(n));

            while (linesThisDispatch < MAX_LINES_PER_DISPATCH) {
                const auto nl = m_readBuf.find('\n');
                if (nl == std::string::npos)
                    break;

                if (nl > MAX_FILTER_LINE_BYTES) {
                    LOG(Log::WARN, "[Socket2::UnixPeer] fd {} sent oversized filter line ({} bytes), disconnecting", m_fd.get(), nl);
                    return false;
                }

                applyFilterLine(std::string_view(m_readBuf.data(), nl));
                m_readBuf.erase(0, nl + 1);
                ++linesThisDispatch;
            }

            if (m_readBuf.size() > MAX_FILTER_LINE_BYTES && m_readBuf.find('\n') == std::string::npos) {
                LOG(Log::WARN, "[Socket2::UnixPeer] fd {} exceeded max filter line size ({} bytes), disconnecting", m_fd.get(), m_readBuf.size());
                return false;
            }

            continue;
        }

        if (n == 0) {
            if (!m_readBuf.empty() && m_readBuf.size() <= MAX_FILTER_LINE_BYTES) {
                applyFilterLine(m_readBuf);
                m_readBuf.clear();
            }
            m_readClosed = true;
            updateEventMask();
            return true;
        }

        if (errno == EINTR)
            continue;

        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return true;

        LOG(Log::DEBUG, "[Socket2::UnixPeer] fd {} read failed: {}", m_fd.get(), strerror(errno));
        return false;
    }

    return true;
}

bool CUnixPeer::flush() {
    while (!m_events.empty()) {
        const auto& event     = m_events.front();
        const auto  REMAINING = event->length() - m_writeOffset;
        const auto  WRITTEN   = write(m_fd.get(), event->c_str() + m_writeOffset, REMAINING);

        if (WRITTEN > 0) {
            const auto writtenBytes = sc<size_t>(WRITTEN);
            m_writeOffset += writtenBytes;
            m_queuedBytes = m_queuedBytes >= writtenBytes ? m_queuedBytes - writtenBytes : 0;
            if (m_writeOffset < event->length())
                return true;

            m_writeOffset = 0;
            m_events.pop_front();
            continue;
        }

        if (WRITTEN < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return true;

        if (WRITTEN < 0 && errno == EINTR)
            continue;

        LOG(Log::ERR, "[Socket2::UnixPeer] fd {} failed writing event: {}", m_fd.get(), WRITTEN < 0 ? strerror(errno) : "write returned 0");
        return false;
    }

    updateEventMask();
    return true;
}

size_t CUnixPeer::queueSize() const {
    return m_events.size();
}

size_t CUnixPeer::queuedBytes() const {
    return m_queuedBytes;
}

bool CUnixPeer::acceptsEvent(std::string_view eventName) const {
    if (!m_filterActive)
        return true;

    return m_filterSet.contains(eventName);
}

bool CUnixPeer::addEvent(const SP<std::string>& x) {
    m_events.emplace_back(x);
    m_queuedBytes += x->size();

    if (!flush())
        return false;

    updateEventMask();
    return true;
}

CUnixImpl::CUnixImpl() : m_socket(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)) {
    if (!m_socket.isValid()) {
        LOG(Log::ERR, "[Socket2::UnixImpl] Couldn't start the Hyprland Socket 2. (1) IPC will not work.");
        return;
    }

    sockaddr_un SERVERADDRESS = {.sun_family = AF_UNIX};
    const auto  PATH          = std::format("{}/.socket2.sock", Core::compositor()->m_instancePath);
    if (PATH.length() > sizeof(SERVERADDRESS.sun_path) - 1) {
        LOG(Log::ERR, "[Socket2::UnixImpl] path is too long. (2) IPC will not work.");
        return;
    }

    strncpy(SERVERADDRESS.sun_path, PATH.c_str(), sizeof(SERVERADDRESS.sun_path) - 1);

    if (bind(m_socket.get(), rc<sockaddr*>(&SERVERADDRESS), SUN_LEN(&SERVERADDRESS)) < 0) {
        LOG(Log::ERR, "[Socket2::UnixImpl] Couldn't bind the Hyprland Socket 2. (3) IPC will not work.");
        return;
    }

    m_socketPath = PATH;

    // 10 max queued.
    if (listen(m_socket.get(), 10) < 0) {
        LOG(Log::ERR, "[Socket2::UnixImpl] Couldn't listen on the Hyprland Socket 2. (4) IPC will not work.");
        unlink(m_socketPath.c_str());
        m_socketPath.clear();
        m_socket.reset();
        return;
    }

    m_eventSource = wl_event_loop_add_fd(Core::compositor()->m_wlEventLoop, m_socket.get(), WL_EVENT_READABLE, ::onServerEvent, this);
}

CUnixImpl::~CUnixImpl() {
    m_peers.clear();

    if (m_eventSource)
        wl_event_source_remove(m_eventSource);

    if (!m_socketPath.empty())
        unlink(m_socketPath.c_str());
}

int CUnixImpl::onServerEvent(int fd, uint32_t mask) {
    if (mask & WL_EVENT_ERROR || mask & WL_EVENT_HANGUP) {
        LOG(Log::ERR, "[Socket2::UnixImpl] hangup?? IPC broke");

        wl_event_source_remove(m_eventSource);
        m_eventSource = nullptr;
        m_socket.reset();

        return 0;
    }

    while (true) {
        CFileDescriptor acceptedConnection{accept4(m_socket.get(), nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK)};
        if (!acceptedConnection.isValid()) {
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                LOG(Log::WARN, "[Socket2::UnixImpl] transient accept4 error: {}", strerror(errno));
            break;
        }

        if (m_peers.size() >= MAX_PEERS) {
            LOG(Log::WARN, "[Socket2::UnixImpl] rejecting connection: max peers ({}) reached", MAX_PEERS);
            continue;
        }

        auto peer = makeShared<CUnixPeer>(std::move(acceptedConnection), this);
        if (!peer->good())
            continue;

        LOG(Log::DEBUG, "[Socket2::UnixImpl] accepted a new client at FD {}", peer->id());
        m_peers.emplace_back(std::move(peer));
    }

    return 0;
}

int CUnixImpl::onClientEvent(int fd, uint32_t mask) {
    const auto PCLIENT = findByFd(fd);
    if (!PCLIENT)
        return 0;

    if (mask & WL_EVENT_ERROR) {
        LOG(Log::DEBUG, "[Socket2::UnixImpl] fd {} errored", fd);
        std::erase(m_peers, PCLIENT);
        return 0;
    }

    if (mask & WL_EVENT_READABLE) {
        if (!PCLIENT->onReadable()) {
            std::erase(m_peers, PCLIENT);
            return 0;
        }
    }

    if (mask & WL_EVENT_HANGUP) {
        LOG(Log::DEBUG, "[Socket2::UnixImpl] fd {} hung up", fd);
        std::erase(m_peers, PCLIENT);
        return 0;
    }

    if (mask & WL_EVENT_WRITABLE) {
        if (!PCLIENT->flush())
            std::erase(m_peers, PCLIENT);
    }

    return 0;
}

void CUnixImpl::removeByFd(int fd) {
    if (fd < 0)
        return;
    std::erase_if(m_peers, [&fd](const auto& e) {
        return e->id() == sc<size_t>(fd); /* This is fine because unix peer IDs are just fds */
    });
}

SP<CUnixPeer> CUnixImpl::findByFd(int fd) const {
    auto it = std::ranges::find_if(m_peers, [&fd](const auto& e) {
        return e->id() == sc<size_t>(fd); /* This is fine because unix peer IDs are just fds */
    });
    if (it == m_peers.end())
        return nullptr;
    return *it;
}

bool CUnixImpl::send(std::string&& x) {
    if (m_peers.empty())
        return true;

    auto       p         = makeShared<std::string>(std::move(x));
    const auto eventName = extractEventName(*p);

    for (auto it = m_peers.begin(); it != m_peers.end();) {
        const auto& PEER = *it;

        if (!PEER->acceptsEvent(eventName)) {
            ++it;
            continue;
        }

        if (PEER->queueSize() >= MAX_QUEUED_EVENTS || PEER->queuedBytes() + p->size() > MAX_QUEUED_BYTES) {
            LOG(Log::ERR, "[Socket2::UnixImpl] fd {} overflowed event queue ({} events, {} bytes), removing", PEER->id(), PEER->queueSize(), PEER->queuedBytes());
            it = m_peers.erase(it);
            continue;
        }

        if (!PEER->addEvent(p)) {
            it = m_peers.erase(it);
            continue;
        }

        ++it;
    }

    return true;
}