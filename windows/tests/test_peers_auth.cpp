#include <winsock2.h>
#include <ws2tcpip.h>
#include "HostInternal.h"
#include "SettingsStore.h"
#include "WinFs.h"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using namespace tv;
using namespace tv::host_detail;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL: %s (%s:%d)\n", #cond, __FILE__, __LINE__); \
            return 1;                                                            \
        }                                                                        \
    } while (0)

namespace {

struct HttpReply {
    int status = 0;
    std::string headers;
    std::string body;
};

HttpReply rawRequest(int port, const std::string& method, const std::string& path,
                     const std::string& hostHeader,
                     const std::vector<std::pair<std::string, std::string>>& extraHeaders = {},
                     const std::string& body = {}) {
    HttpReply out;
    SOCKET fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd == INVALID_SOCKET) return out;

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        closesocket(fd);
        return out;
    }

    std::string req = method + " " + path + " HTTP/1.1\r\n"
                      "Host: " + hostHeader + "\r\n"
                      "Connection: close\r\n";
    for (const auto& [k, v] : extraHeaders) {
        req += k + ": " + v + "\r\n";
    }
    if (!body.empty()) {
        req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    req += "\r\n" + body;

    size_t sent = 0;
    while (sent < req.size()) {
        int n = send(fd, req.data() + sent, static_cast<int>(req.size() - sent), 0);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }

    std::string raw;
    char buf[4096];
    for (;;) {
        int n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        raw.append(buf, static_cast<size_t>(n));
    }
    closesocket(fd);

    const size_t sep = raw.find("\r\n\r\n");
    if (sep == std::string::npos) return out;
    out.headers = raw.substr(0, sep);
    out.body = raw.substr(sep + 4);
    const size_t sp1 = out.headers.find(' ');
    if (sp1 != std::string::npos) {
        out.status = std::atoi(out.headers.c_str() + sp1 + 1);
    }
    return out;
}

} // namespace

int main() {
    HostState state;
    state.test = false;
    state.localKey = settings::generateLocalKey();
    state.net.authority = "win.ts.net:7443";
    state.net.selfIps = {"100.64.0.10"};
    TailnetPeer viewerPeer;
    viewerPeer.id = "viewer-phone";
    viewerPeer.name = "Phone";
    viewerPeer.dns = "phone.ts.net";
    viewerPeer.os = "iOS";
    viewerPeer.online = true;
    viewerPeer.ips = {"100.64.0.99"};
    state.net.peers.push_back(viewerPeer);

    wchar_t tempDir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tempDir);
    const std::wstring logPath = fs::join(tempDir, L"cokacremote-auth-" + std::to_wstring(GetCurrentProcessId()) + L".log");
    DeleteFileW(logPath.c_str());
    state.accessLog.setPath(logPath);
    state.auth.reset(tr_auth_create(""));
    CHECK(state.auth != nullptr);

    state.directCfg.enabled = true;
    state.directCfg.token = "A3K9M7";

    std::atomic<bool> trustedProxy{true};
    state.tailscaleProxyVerifier = [&](int, int) { return trustedProxy.load(); };

    http::Server mainSrv;
    CHECK(mainSrv.wsaOk());
    const int mainPort = mainSrv.bind_to_any_port("127.0.0.1");
    CHECK(mainPort > 0);
    state.port = mainPort;
    state.localHost = "127.0.0.1:" + std::to_string(mainPort);
    state.local = [&](const Req& r) {
        if (r.get_header_value("Host") != state.localHost || r.has_header("X-Forwarded-For")) return false;
        return constantTimeEqual(r.get_header_value("X-CokacRemote-Local"), state.localKey);
    };

    ProgressiveDiscovery progDisc;
    std::atomic<bool> quitting{false};
    registerTailnetAuth(mainSrv, state);
    registerPeersRoute(mainSrv, state, progDisc, quitting);
    mainSrv.Post("/api/settings", [&](const Req& r, Res& res) {
        if (!state.local(r)) return replyError(res, "Local settings required", 403);
        auto doc = MutJsonDoc::object();
        doc.root().set("ok", true);
        reply(res, doc);
    });

    http::Server directSrv;
    CHECK(directSrv.wsaOk());
    const int directPort = directSrv.bind_to_any_port("127.0.0.1");
    CHECK(directPort > 0);
    registerDirectAuth(directSrv, state);
    registerPeersRoute(directSrv, state, progDisc, quitting);

    std::thread mainThread([&] { mainSrv.listen_after_bind(); });
    std::thread directThread([&] { directSrv.listen_after_bind(); });

    int rc = 0;
    do {
        // 1. Local panel request -> 200
        auto rLocal = rawRequest(mainPort, "GET", "/api/peers", state.localHost,
                                 {{"X-CokacRemote-Local", state.localKey}});
        auto localJson = JsonDoc::parse(rLocal.body);
        if (rLocal.status != 200 || !localJson || !localJson.root().isArray()) {
            std::fprintf(stderr, "FAIL: local /api/peers status=%d body=%s\n", rLocal.status, rLocal.body.c_str());
            rc = 1;
            break;
        }

        // 2a. No remote password set: every remote request is refused, including sign-in.
        const std::string password = "correct horse battery";
        using Headers = std::vector<std::pair<std::string, std::string>>;
        const Headers viewer = {{"X-Forwarded-For", "100.64.0.99"}, {"Origin", "https://win.ts.net:7443"}};
        auto remote = [&](const char* method, const char* path, const std::string& session = {}, const std::string& body = {}) {
            Headers h = viewer;
            if (!session.empty()) h.push_back({"X-CokacRemote-Session", session});
            return rawRequest(mainPort, method, path, "win.ts.net:7443", h, body);
        };
        const char* guarded[][2] = {{"GET", "/api/peers"}, {"GET", "/api/status"}, {"GET", "/api/clipboard"},
                                    {"POST", "/api/clipboard"}, {"POST", "/api/files/upload"},
                                    {"GET", "/api/files/download"}, {"POST", "/api/offer"}, {"POST", "/api/displays"},
                                    {"GET", "/api/drop-target"}, {"DELETE", "/api/sessions/x"}, {"POST", "/api/settings"}};
        auto allRefused = [&](const char* when, const std::string& session) {
            for (auto& route : guarded) {
                auto reply = remote(route[0], route[1], session);
                if (reply.status != 401) {
                    std::fprintf(stderr, "FAIL: %s: %s %s status=%d\n", when, route[0], route[1], reply.status);
                    return false;
                }
            }
            return true;
        };
        if (!allRefused("no password set", "") || remote("POST", "/api/auth/password", "", password).status != 401) { rc = 1; break; }

        // 2b. Password set: refused without a session, with a made-up session and after a wrong password.
        char record[TR_AUTH_RECORD_CAP]{};
        if (!tr_password_hash(password.data(), password.size(), record)) { rc = 1; break; }
        tr_auth_replace(state.auth.get(), record);
        if (!allRefused("not signed in", "") || !allRefused("made-up session", std::string(64, 'a')) ||
            remote("POST", "/api/auth/password", "", "wrong password").status != 401) { rc = 1; break; }

        auto rLogin = remote("POST", "/api/auth/password", "", password);
        const std::string session = JsonDoc::parse(rLogin.body).root().str("session");
        if (rLogin.status != 200 || session.size() != 64) {
            std::fprintf(stderr, "FAIL: login status=%d\n", rLogin.status);
            rc = 1;
            break;
        }
        // 2c. The session belongs to the device that signed in.
        auto rStolen = rawRequest(mainPort, "GET", "/api/peers", "win.ts.net:7443",
                                  {{"X-Forwarded-For", "100.64.0.10"}, {"X-CokacRemote-Session", session}});
        if (rStolen.status != 401) {
            std::fprintf(stderr, "FAIL: session used from another device status=%d\n", rStolen.status);
            rc = 1;
            break;
        }

        // 2. Signed-in remote request -> 200
        auto rTailnet = remote("GET", "/api/peers", session);
        auto tailnetJson = JsonDoc::parse(rTailnet.body);
        if (rTailnet.status != 200 || !tailnetJson || !tailnetJson.root().isArray() || rTailnet.body != rLocal.body) {
            std::fprintf(stderr, "FAIL: tailnet /api/peers status=%d body=%s\n", rTailnet.status, rTailnet.body.c_str());
            rc = 1;
            break;
        }

        // 3. Direct Network authenticated request -> 403
        auto rDirectAuth = rawRequest(directPort, "GET", "/api/peers",
                                      "127.0.0.1:" + std::to_string(directPort),
                                      {{"Cookie", "tr_direct=" + state.directCfg.token}});
        if (rDirectAuth.status != 403) {
            std::fprintf(stderr, "FAIL: direct auth /api/peers status=%d\n", rDirectAuth.status);
            rc = 1;
            break;
        }

        // 4. Direct Network unauthenticated request -> 401/403
        auto rDirectUnauth = rawRequest(directPort, "GET", "/api/peers",
                                        "127.0.0.1:" + std::to_string(directPort));
        if (rDirectUnauth.status != 401 && rDirectUnauth.status != 403) {
            std::fprintf(stderr, "FAIL: direct unauth /api/peers status=%d\n", rDirectUnauth.status);
            rc = 1;
            break;
        }

        // 5. Unauthenticated / untrusted remote requests on main listener -> 403
        auto rNoXff = rawRequest(mainPort, "GET", "/api/peers", "win.ts.net:7443");
        auto rWrongHost = rawRequest(mainPort, "GET", "/api/peers", "other.ts.net:7443",
                                     {{"X-Forwarded-For", "100.64.0.99"}});
        auto rUnknownIp = rawRequest(mainPort, "GET", "/api/peers", "win.ts.net:7443",
                                     {{"X-Forwarded-For", "100.64.0.200"}});
        auto rFunnel = rawRequest(mainPort, "GET", "/api/peers", "win.ts.net:7443",
                                  {{"X-Forwarded-For", "100.64.0.99"}, {"Tailscale-Funnel-Request", "?1"}});
        trustedProxy.store(false);
        auto rUntrustedProxy = rawRequest(mainPort, "GET", "/api/peers", "win.ts.net:7443",
                                          {{"X-Forwarded-For", "100.64.0.99"}});
        trustedProxy.store(true);
        if (rNoXff.status != 403 || rWrongHost.status != 403 || rUnknownIp.status != 403 ||
            rFunnel.status != 403 || rUntrustedProxy.status != 403) {
            std::fprintf(stderr, "FAIL: unauth checks %d %d %d %d %d\n",
                         rNoXff.status, rWrongHost.status, rUnknownIp.status,
                         rFunnel.status, rUntrustedProxy.status);
            rc = 1;
            break;
        }

        // 6. Local-only admin route remains 403 for Tailscale remote viewer
        auto rRemoteSettings = rawRequest(mainPort, "POST", "/api/settings", "win.ts.net:7443",
                                          {{"X-Forwarded-For", "100.64.0.99"},
                                           {"Origin", "https://win.ts.net:7443"},
                                           {"X-CokacRemote-Session", session},
                                           {"Content-Type", "application/json"}},
                                          "{}");
        if (rRemoteSettings.status != 403) {
            std::fprintf(stderr, "FAIL: remote /api/settings status=%d\n", rRemoteSettings.status);
            rc = 1;
            break;
        }

        // 7. Signing out ends the session at once.
        if (remote("POST", "/api/auth/logout", session).status != 200 || !allRefused("signed out", session)) { rc = 1; break; }

        // 8. The access log names each event and never holds the password or session.
        std::string log;
        for (const auto& line : state.accessLog.tail(100)) log += line + "\n";
        for (const char* event : {" login-refused ", " login-failed ", " login-ok ", " logout "}) {
            if (log.find(event) == std::string::npos) {
                std::fprintf(stderr, "FAIL: access log lacks%s\n%s", event, log.c_str());
                rc = 1;
            }
        }
        if (log.find("password") != std::string::npos || log.find("horse") != std::string::npos ||
            log.find(session) != std::string::npos) rc = 1;
    } while (false);

    quitting.store(true);
    mainSrv.stop();
    directSrv.stop();
    mainThread.join();
    directThread.join();
    if (progDisc.worker.joinable()) progDisc.worker.join();

    DeleteFileW(logPath.c_str());
    if (rc == 0) std::puts("test_peers_auth: PASS");
    return rc;
}
