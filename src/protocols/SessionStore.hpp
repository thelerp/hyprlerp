#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#include <hyprutils/math/Box.hpp>

struct SSessionToplevelState {
    std::string           monitorName;
    std::string           workspaceName;
    Hyprutils::Math::CBox floatingBox;
    bool                  hasFloatingBox = false;
    bool                  floating       = false;
    bool                  hasFloating    = false;
    bool                  maximized      = false;
    bool                  fullscreen     = false;
    bool                  pinned         = false;
    bool                  populated      = false;
};

struct SPersistedSession {
    std::unordered_map<std::string, SSessionToplevelState> toplevels;
    bool                                                   dirty = false;
};

class CSessionStore {
  public:
    static constexpr size_t MAX_TOPLEVELS_PER_SESSION = 256;
    static constexpr size_t MAX_SESSION_FILE_BYTES    = 256 * 1024;
    static constexpr double MAX_RESTORE_COORD         = 65536.0;

    static bool             isValidBox(const Hyprutils::Math::CBox& box);
    static std::string      generateSessionId();

    void                                 setStorageDirOverride(std::optional<std::filesystem::path> dir);
    std::optional<std::filesystem::path> sessionFilePath(std::string_view sessionId) const;

    std::optional<SPersistedSession>     load(std::string_view sessionId) const;
    void                                 save(std::string_view sessionId, const SPersistedSession& session) const;
    void                                 remove(std::string_view sessionId) const;

  private:
    std::optional<std::filesystem::path> m_storageDirOverride;
};
