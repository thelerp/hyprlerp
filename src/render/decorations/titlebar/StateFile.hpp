#pragma once

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

namespace TitleBarDecor::StateFile {
    inline std::filesystem::path path(std::string_view name) {
        if (const char* state = std::getenv("XDG_STATE_HOME"); state && *state)
            return std::filesystem::path{state} / "hyprdecor" / name;
        if (const char* home = std::getenv("HOME"); home && *home)
            return std::filesystem::path{home} / ".local/state/hyprdecor" / name;
        if (const char* runtime = std::getenv("XDG_RUNTIME_DIR"); runtime && *runtime)
            return std::filesystem::path{runtime} / "hyprdecor" / name;
        return {};
    }

    namespace detail {
        inline std::string randomSuffix() {
            static constexpr char        HEX[] = "0123456789abcdef";
            std::array<unsigned char, 8> bytes{};
            if (::getrandom(bytes.data(), bytes.size(), 0) != static_cast<ssize_t>(bytes.size())) {
                const auto seed = static_cast<uint64_t>(::getpid()) ^ reinterpret_cast<uintptr_t>(bytes.data());
                for (size_t i = 0; i < bytes.size(); ++i)
                    bytes[i] = static_cast<unsigned char>((seed >> (i * 8)) & 0xFF);
            }
            std::string out;
            out.reserve(bytes.size() * 2);
            for (unsigned char b : bytes) {
                out.push_back(HEX[b >> 4]);
                out.push_back(HEX[b & 0x0F]);
            }
            return out;
        }

        inline bool writeAll(int fd, std::string_view data) {
            size_t written = 0;
            while (written < data.size()) {
                const ssize_t n = ::write(fd, data.data() + written, data.size() - written);
                if (n < 0) {
                    if (errno == EINTR)
                        continue;
                    return false;
                }
                written += static_cast<size_t>(n);
            }
            return true;
        }
    }

    template <typename Write>
    inline void saveAtomic(const std::filesystem::path& target, Write&& write) {
        if (target.empty())
            return;

        std::error_code ec;
        const auto      parent = target.parent_path();
        if (!parent.empty()) {
            std::filesystem::create_directories(parent, ec);
            if (ec)
                return;
            ::chmod(parent.c_str(), 0700);
        }

        std::ostringstream buf;
        write(buf);
        if (!buf)
            return;
        const std::string data = buf.str();

        std::filesystem::path temp;
        int                   fd = -1;
        for (int attempt = 0; attempt < 8; ++attempt) {
            temp = parent / ("." + target.filename().string() + "." + std::to_string(::getpid()) + "." + detail::randomSuffix() + ".tmp");
            fd   = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (fd >= 0 || errno != EEXIST)
                break;
        }
        if (fd < 0)
            return;

        bool ok = detail::writeAll(fd, data) && ::fsync(fd) == 0;
        if (::close(fd) != 0)
            ok = false;

        if (!ok || ::rename(temp.c_str(), target.c_str()) != 0)
            ::unlink(temp.c_str());
    }
}
