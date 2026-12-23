#include "AccessLog.h"
#include "SettingsStore.h"
#include "WinFs.h"
#include <windows.h>
#include <algorithm>
#include <cstdio>

namespace tv {
namespace {
constexpr uint64_t kRepeatWindowMs = 60 * 1000;

std::string timestamp() {
    SYSTEMTIME t{};
    GetLocalTime(&t);
    TIME_ZONE_INFORMATION tz{};
    const DWORD kind = GetTimeZoneInformation(&tz);
    long bias = tz.Bias;
    if (kind == TIME_ZONE_ID_DAYLIGHT) bias += tz.DaylightBias;
    else if (kind == TIME_ZONE_ID_STANDARD) bias += tz.StandardBias;
    const long offset = bias < 0 ? -bias : bias;
    char out[64]{};
    std::snprintf(out, sizeof(out), "%04u-%02u-%02uT%02u:%02u:%02u%c%02ld:%02ld", t.wYear, t.wMonth, t.wDay,
                  t.wHour, t.wMinute, t.wSecond, bias <= 0 ? '+' : '-', offset / 60, offset % 60);
    return out;
}

// Keeps a value on one line: names come from other machines.
std::string clean(std::string_view text) {
    std::string out(text.substr(0, 200));
    bool quote = false;
    for (char& c : out) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7F) c = '?';
        else if (c == '"') { c = '\''; quote = true; }
        else if (c == ' ' || c == '=') quote = true;
    }
    return quote ? "\"" + out + "\"" : out;
}

std::string readAll(const std::wstring& path) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    std::string out;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart <= 16 * 1024 * 1024) {
        out.resize(static_cast<size_t>(size.QuadPart));
        DWORD got = 0;
        if (!ReadFile(f, out.data(), static_cast<DWORD>(out.size()), &got, nullptr)) got = 0;
        out.resize(got);
    }
    CloseHandle(f);
    return out;
}

struct SessionRecord {
    AccessLog& log;
    std::string peer, name;
    uint64_t started = GetTickCount64();
    SessionRecord(AccessLog& l, std::string p, std::string n) : log(l), peer(std::move(p)), name(std::move(n)) {}
    ~SessionRecord() {
        const std::string seconds = std::to_string((GetTickCount64() - started) / 1000) + "s";
        log.record("session-end", {{"peer", peer}, {"name", name}, {"length", seconds}});
    }
};
} // namespace

AccessLog::AccessLog(std::wstring path, uint64_t maxBytes) : path_(std::move(path)), maxBytes_(maxBytes) {}

std::wstring AccessLog::defaultPath() {
    const auto key = settings::defaultLocalKeyPath();
    return key.empty() ? std::wstring{} : fs::join(fs::parentPath(key), L"access.log");
}

void AccessLog::record(std::string_view event, Fields fields) {
    if (path_.empty()) return;
    std::string line = timestamp() + " " + clean(event);
    for (const auto& [key, value] : fields) {
        if (value.empty()) continue;
        line += " " + std::string(key) + "=" + clean(value);
    }
    line += "\n";
    std::lock_guard lock(mutex_);
    append(line);
}

void AccessLog::recordLimited(std::string_view event, std::string_view peer) {
    {
        const uint64_t now = GetTickCount64();
        const std::string key = std::string(event) + " " + std::string(peer);
        std::lock_guard lock(mutex_);
        if (key == lastLimited_ && now - lastLimitedAt_ < kRepeatWindowMs) return;
        lastLimited_ = key;
        lastLimitedAt_ = now;
    }
    record(event, {{"peer", peer}});
}

void AccessLog::append(const std::string& line) {
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (GetFileAttributesExW(path_.c_str(), GetFileExInfoStandard, &info)) {
        if (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) return;
        const uint64_t size = (uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
        if (size > 0 && size + line.size() > maxBytes_)
            MoveFileExW(path_.c_str(), (path_ + L".1").c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    HANDLE f = CreateFileW(path_.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        OutputDebugStringW(L"CokacRemote: could not write the access log\n");
        return;
    }
    DWORD written = 0;
    WriteFile(f, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
    CloseHandle(f);
}

std::vector<std::string> AccessLog::tail(size_t count) const {
    std::vector<std::string> lines;
    if (path_.empty() || !count) return lines;
    std::lock_guard lock(mutex_);
    for (const auto& file : {path_ + L".1", path_}) {
        const std::string text = readAll(file);
        for (size_t pos = 0; pos < text.size();) {
            size_t end = text.find('\n', pos);
            if (end == std::string::npos) end = text.size();
            if (end > pos) lines.push_back(text.substr(pos, end - pos));
            pos = end + 1;
        }
    }
    if (lines.size() > count) lines.erase(lines.begin(), lines.end() - static_cast<ptrdiff_t>(count));
    return lines;
}

std::shared_ptr<void> recordSession(AccessLog& log, std::string peer, std::string name) {
    log.record("session-start", {{"peer", peer}, {"name", name}});
    return std::make_shared<SessionRecord>(log, std::move(peer), std::move(name));
}
} // namespace tv
