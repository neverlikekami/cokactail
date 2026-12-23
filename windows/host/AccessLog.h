#pragma once
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace tv {
// Append-only record of who reached this host and when: sign-ins that worked or
// failed, remote sessions starting and ending, and password changes. One event
// per line:
//
//   2026-12-19T21:30:05+09:00 login-ok peer=100.64.0.9
//
// Never holds a password, a session token, anything typed or shown, or a file
// name. Past maxBytes the file becomes access.log.1, replacing the previous one.
class AccessLog {
public:
    using Fields = std::initializer_list<std::pair<std::string_view, std::string_view>>;

    // An empty path disables the log (tests and fixtures).
    explicit AccessLog(std::wstring path = {}, uint64_t maxBytes = 1024 * 1024);

    // Call before the host starts serving.
    void setPath(std::wstring path) { path_ = std::move(path); }
    void record(std::string_view event, Fields fields = {});
    // For events a remote device can repeat at will: written at most once a
    // minute while the same device keeps repeating the same event.
    void recordLimited(std::string_view event, std::string_view peer);

    // The newest `count` lines, oldest first, read across the rotated file too.
    std::vector<std::string> tail(size_t count) const;

    // %ProgramData%\CokacRemote\access.log, inside the private settings folder.
    static std::wstring defaultPath();

private:
    void append(const std::string& line);

    std::wstring path_;
    uint64_t maxBytes_;
    mutable std::mutex mutex_;
    std::string lastLimited_;
    uint64_t lastLimitedAt_ = 0;
};

// Logs session-start now and session-end when the last owner lets go, so every
// way a session can close is covered.
std::shared_ptr<void> recordSession(AccessLog& log, std::string peer, std::string name);
} // namespace tv
