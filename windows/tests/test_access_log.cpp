#include "AccessLog.h"
#include "WinFs.h"
#include <windows.h>
#include <cstdio>

using namespace tv;
#define CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "FAIL: %s (%s:%d)\n", #cond, __FILE__, __LINE__); return 1; } } while (0)

int main() {
    wchar_t dir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, dir);
    const std::wstring path = fs::join(dir, L"cokacremote-log-" + std::to_wstring(GetCurrentProcessId()) + L".log");
    const std::wstring rotated = path + L".1";
    DeleteFileW(path.c_str());
    DeleteFileW(rotated.c_str());

    AccessLog(L"").record("ignored"); // disabled log: no file, no crash

    AccessLog log(path, 600);
    log.record("login-ok", {{"peer", "100.64.0.9"}, {"name", ""}});
    auto lines = log.tail(10);
    CHECK(lines.size() == 1);
    CHECK(lines[0].size() == std::string("2026-12-19T21:30:05+09:00 login-ok peer=100.64.0.9").size());
    CHECK(lines[0].ends_with(" login-ok peer=100.64.0.9"));

    // A hostile device name cannot forge a second line.
    log.record("session-start", {{"name", "evil\n2026 login-ok \"x\""}});
    lines = log.tail(10);
    CHECK(lines.size() == 2);
    CHECK(lines[1].ends_with("name=\"evil?2026 login-ok 'x'\""));

    // Repeats a remote device can cause at will are written once.
    for (int i = 0; i < 50; ++i) log.recordLimited("login-blocked", "100.64.0.9");
    CHECK(log.tail(10).size() == 3);

    { auto session = recordSession(log, "100.64.0.9", "phone"); }
    lines = log.tail(2);
    CHECK(lines[0].find(" session-start ") != std::string::npos);
    CHECK(lines[1].ends_with(" session-end peer=100.64.0.9 name=phone length=0s"));

    // Rotation keeps the file small and tail reads across both files.
    for (int i = 0; i < 12; ++i) log.record("login-failed", {{"peer", std::to_string(i)}});
    WIN32_FILE_ATTRIBUTE_DATA info{};
    CHECK(GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info) && info.nFileSizeLow <= 600);
    CHECK(GetFileAttributesW(rotated.c_str()) != INVALID_FILE_ATTRIBUTES);
    lines = log.tail(12);
    CHECK(lines.size() == 12 && lines[0].ends_with("peer=0") && lines[11].ends_with("peer=11"));

    DeleteFileW(path.c_str());
    DeleteFileW(rotated.c_str());
    std::puts("test_access_log: PASS");
    return 0;
}
