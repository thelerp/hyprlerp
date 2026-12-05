#include "SessionStore.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <format>
#include <random>
#include <sstream>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include <hyprutils/memory/Casts.hpp>

namespace fs = std::filesystem;
using Hyprutils::Math::CBox;
using Hyprutils::Memory::rc;
using Hyprutils::Memory::sc;

namespace {
    std::string hexEncode(std::string_view input) {
        static constexpr char HEX[] = "0123456789abcdef";
        std::string           out;
        out.reserve(input.size() * 2);
        for (unsigned char c : input) {
            out.push_back(HEX[c >> 4]);
            out.push_back(HEX[c & 0x0F]);
        }
        return out;
    }

    std::optional<std::string> hexDecode(std::string_view input) {
        if (input == "-")
            return std::string{};
        if (input.size() % 2 != 0)
            return std::nullopt;
        auto nibble = [](char c) -> int {
            if (c >= '0' && c <= '9')
                return c - '0';
            if (c >= 'a' && c <= 'f')
                return 10 + (c - 'a');
            if (c >= 'A' && c <= 'F')
                return 10 + (c - 'A');
            return -1;
        };
        std::string out;
        out.reserve(input.size() / 2);
        for (size_t i = 0; i < input.size(); i += 2) {
            const int hi = nibble(input[i]);
            const int lo = nibble(input[i + 1]);
            if (hi < 0 || lo < 0)
                return std::nullopt;
            out.push_back(sc<char>((hi << 4) | lo));
        }
        return out;
    }

    std::string encodeField(std::string_view s) {
        return s.empty() ? "-" : hexEncode(s);
    }

    std::string safeFileStem(std::string_view sessionId) {
        // stay under NAME_MAX for very long session IDs
        const std::string hex = hexEncode(sessionId);
        if (hex.size() <= 200)
            return hex;

        uint64_t hash = 14695981039346656037ULL;
        for (unsigned char c : sessionId) {
            hash ^= c;
            hash *= 1099511628211ULL;
        }
        return std::format("{}_{:016x}", hex.substr(0, 160), hash);
    }

    std::string randomHex(size_t numBytes) {
        std::vector<unsigned char> bytes(numBytes);
        const ssize_t              got = ::getrandom(bytes.data(), bytes.size(), 0);
        if (got != sc<ssize_t>(bytes.size())) {
            std::random_device rd;
            for (auto& b : bytes)
                b = sc<unsigned char>(rd());
        }
        return hexEncode({rc<const char*>(bytes.data()), bytes.size()});
    }

    bool writeAll(int fd, std::string_view data) {
        size_t written = 0;
        while (written < data.size()) {
            const ssize_t n = ::write(fd, data.data() + written, data.size() - written);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                return false;
            }
            written += sc<size_t>(n);
        }
        return true;
    }
}

bool CSessionStore::isValidBox(const CBox& box) {
    return std::isfinite(box.x) && std::isfinite(box.y) && std::isfinite(box.w) && std::isfinite(box.h) && std::abs(box.x) <= MAX_RESTORE_COORD &&
        std::abs(box.y) <= MAX_RESTORE_COORD && box.w >= 16.0 && box.h >= 16.0 && box.w <= 16384.0 && box.h <= 16384.0;
}

std::string CSessionStore::generateSessionId() {
    return randomHex(16);
}

void CSessionStore::setStorageDirOverride(std::optional<fs::path> dir) {
    m_storageDirOverride = std::move(dir);
}

std::optional<fs::path> CSessionStore::sessionFilePath(std::string_view sessionId) const {
    if (sessionId.empty())
        return std::nullopt;

    fs::path base;
    if (m_storageDirOverride) {
        base = *m_storageDirOverride;
    } else if (const char* xdgState = std::getenv("XDG_STATE_HOME"); xdgState && xdgState[0] != '\0') {
        base = fs::path{xdgState} / "hyprlerp" / "sessions";
    } else if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
        base = fs::path{home} / ".local" / "state" / "hyprlerp" / "sessions";
    } else {
        return std::nullopt;
    }

    return base / (safeFileStem(sessionId) + ".session");
}

std::optional<SPersistedSession> CSessionStore::load(std::string_view sessionId) const {
    const auto PATH = sessionFilePath(sessionId);
    if (!PATH)
        return std::nullopt;

    const int fd = ::open(PATH->c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return std::nullopt;

    struct stat sb{};
    if (::fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode) || sb.st_size < 0 || sc<uint64_t>(sb.st_size) > MAX_SESSION_FILE_BYTES) {
        ::close(fd);
        return std::nullopt;
    }

    std::string content;
    content.reserve(sc<size_t>(sb.st_size));
    std::array<char, 4096> buf{};
    for (;;) {
        const ssize_t n = ::read(fd, buf.data(), buf.size());
        if (n < 0) {
            if (errno == EINTR)
                continue;
            ::close(fd);
            return std::nullopt;
        }
        if (n == 0)
            break;
        if (content.size() + sc<size_t>(n) > MAX_SESSION_FILE_BYTES) {
            ::close(fd);
            return std::nullopt;
        }
        content.append(buf.data(), sc<size_t>(n));
    }
    ::close(fd);

    std::istringstream in(content);
    std::string        header;
    if (!std::getline(in, header) || header != "v1")
        return std::nullopt;

    SPersistedSession loaded;
    std::string       line;
    while (std::getline(in, line)) {
        if (line.empty())
            continue;
        if (loaded.toplevels.size() >= MAX_TOPLEVELS_PER_SESSION)
            break;

        std::istringstream iss(line);
        std::string        tag, nameHex, monHex, wsHex;
        int                hasBox = 0, hasFloat = 0, floating = 0, maximized = 0, fullscreen = 0, pinned = 0;
        double             x = 0.0, y = 0.0, w = 0.0, h = 0.0;
        if (!(iss >> tag >> nameHex >> monHex >> wsHex >> hasBox >> x >> y >> w >> h >> hasFloat >> floating >> maximized >> fullscreen >> pinned))
            continue;
        if (tag != "t")
            continue;

        const auto NAME = hexDecode(nameHex);
        const auto MON  = hexDecode(monHex);
        const auto WS   = hexDecode(wsHex);
        if (!NAME || NAME->empty() || !MON || !WS)
            continue;

        SSessionToplevelState st;
        st.monitorName    = *MON;
        st.workspaceName  = *WS;
        st.floatingBox    = CBox{x, y, w, h};
        st.hasFloatingBox = hasBox != 0 && isValidBox(st.floatingBox);
        if (!st.hasFloatingBox)
            st.floatingBox = {};
        st.hasFloating = hasFloat != 0;
        st.floating    = floating != 0;
        st.maximized   = maximized != 0;
        st.fullscreen  = fullscreen != 0;
        st.pinned      = pinned != 0;
        st.populated   = true;

        loaded.toplevels[*NAME] = std::move(st);
    }

    if (loaded.toplevels.empty())
        return std::nullopt;

    return loaded;
}

void CSessionStore::save(std::string_view sessionId, const SPersistedSession& session) const {
    const bool hasPopulated = std::ranges::any_of(session.toplevels, [](const auto& kv) { return kv.second.populated; });
    if (!hasPopulated) {
        remove(sessionId);
        return;
    }

    const auto PATH = sessionFilePath(sessionId);
    if (!PATH)
        return;

    std::error_code ec;
    fs::create_directories(PATH->parent_path(), ec);
    if (ec)
        return;
    ::chmod(PATH->parent_path().c_str(), 0700);

    std::string payload = "v1\n";
    for (const auto& [name, st] : session.toplevels) {
        if (!st.populated)
            continue;
        payload += std::format("t {} {} {} {} {} {} {} {} {} {} {} {} {}\n", encodeField(name), encodeField(st.monitorName), encodeField(st.workspaceName),
                               st.hasFloatingBox ? 1 : 0, std::round(st.floatingBox.x), std::round(st.floatingBox.y), std::round(st.floatingBox.w),
                               std::round(st.floatingBox.h), st.hasFloating ? 1 : 0, st.floating ? 1 : 0, st.maximized ? 1 : 0, st.fullscreen ? 1 : 0,
                               st.pinned ? 1 : 0);
    }

    fs::path temp;
    int      fd = -1;
    for (int attempt = 0; attempt < 8; ++attempt) {
        temp = PATH->parent_path() / std::format(".{}.{}.{}.tmp", PATH->filename().string(), ::getpid(), randomHex(6));
        fd   = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0 || errno != EEXIST)
            break;
    }
    if (fd < 0)
        return;

    bool ok = writeAll(fd, payload) && ::fsync(fd) == 0;
    if (::close(fd) != 0)
        ok = false;

    if (!ok || ::rename(temp.c_str(), PATH->c_str()) != 0)
        ::unlink(temp.c_str());
}

void CSessionStore::remove(std::string_view sessionId) const {
    const auto PATH = sessionFilePath(sessionId);
    if (!PATH)
        return;
    std::error_code ec;
    fs::remove(*PATH, ec);
}
