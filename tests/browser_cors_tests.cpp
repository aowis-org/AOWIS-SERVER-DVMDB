#include "aowis/dvmdb/browser_cors.h"

#include <httplib.h>

#include <atomic>
#include <iostream>
#include <stdexcept>
#include <thread>

using aowis::dvmdb::http::configureBrowserCors;
using aowis::dvmdb::http::validateBrowserOrigins;

namespace {
void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

constexpr const char* gui = "https://controller.example.org";
constexpr const char* local = "http://aowis-server-gui-dist.localhost";

void validation() {
    validateBrowserOrigins({gui, local, "https://other.example.org:8443",
                            "http://[::1]:8080", "http://127.0.0.1:8080"});
    for (const std::string bad : {"*", "null", "", "https://*.example.org",
             "ftp://example.org", "https://example.org/", "https://example.org/path",
             "https://user@example.org", "https://example.org?x=y", "https://example.org#x",
             "https://example.org:443", "http://example.org:80", "https://example.org:99999",
             "https://example.org:0", "https://example.org:080",
             "https://example.org\r\nX-Test: injection", "https://a..example.org",
             "https://[abcd]", "https://example.org,https://other.example.org"}) {
        bool rejected = false;
        try { validateBrowserOrigins({bad}); }
        catch (const std::invalid_argument&) { rejected = true; }
        check(rejected, "unsafe CORS origin accepted");
    }
    bool rejected = false;
    try { validateBrowserOrigins({gui, gui}); }
    catch (const std::invalid_argument&) { rejected = true; }
    check(rejected, "duplicate CORS origin accepted");
}

void exercise(bool enabled) {
    httplib::Server server;
    configureBrowserCors(server, enabled
        ? aowis::dvmdb::http::BrowserOrigins{gui, local}
        : aowis::dvmdb::http::BrowserOrigins{});
    std::atomic<int> writes{0};
    server.Get("/dvmdb/v1/repository", [](const auto&, auto& res) {
        res.set_content("repository", "text/plain");
        res.set_header("X-AOWIS-Bundle-Head", "revision-id");
        res.set_header("X-AOWIS-Bundle-Complete", "true");
    });
    server.Post("/dvmdb/v1/projects", [&](const auto&, auto& res) {
        ++writes;
        res.status = 201;
    });
    server.Get("/dvmdb/v1/busy", [](const auto&, auto& res) {
        res.status = 503;
        res.set_header("Retry-After", "1");
    });
    const int port = server.bind_to_any_port("127.0.0.1");
    check(port > 0, "cannot bind test server");
    std::thread listener([&] { server.listen_after_bind(); });
    struct Stop {
        httplib::Server& server;
        std::thread& listener;
        ~Stop() { server.stop(); listener.join(); }
    } stop{server, listener};
    server.wait_until_ready();
    httplib::Client client("127.0.0.1", port);
    client.set_connection_timeout(3);
    client.set_read_timeout(3);
    auto native = client.Get("/dvmdb/v1/repository");
    check(native && native->status == 200 && !native->has_header("Access-Control-Allow-Origin")
        && native->get_header_value("Vary").find("Origin") != std::string::npos, "native GET");
    auto nativeWrite = client.Post("/dvmdb/v1/projects", "{}", "application/json");
    check(nativeWrite && nativeWrite->status == 201 && writes == 1, "native POST");
    for (const std::string origin : {"https://evil.example.org", "https://controller.example.org.evil",
            "http://controller.example.org", "https://controller.example.org:8443", "null"}) {
        const httplib::Headers headers{{"Origin", origin}};
        auto denied = client.Get("/dvmdb/v1/repository", headers);
        check(denied && denied->status == 403 && !denied->has_header("Access-Control-Allow-Origin"),
              "foreign origin read");
        auto deniedWrite = client.Post("/dvmdb/v1/projects", headers, "{}", "text/plain");
        check(deniedWrite && deniedWrite->status == 403 && writes == 1, "foreign simple write ran");
    }
    auto duplicate = client.Post("/dvmdb/v1/projects",
        httplib::Headers{{"Origin", gui}, {"Origin", local}}, "{}", "text/plain");
    check(duplicate && duplicate->status == 403 && writes == 1, "duplicate Origin");
    const httplib::Headers headers{{"Origin", gui}};
    auto get = client.Get("/dvmdb/v1/repository", headers);
    check(get && get->status == (enabled ? 200 : 403), "configured/disabled origin");
    if (!enabled) return;
    check(get->get_header_value("Access-Control-Allow-Origin") == gui &&
          !get->has_header("Access-Control-Allow-Credentials"), "exact origin, no credentials");
    check(get->get_header_value("Access-Control-Expose-Headers").find("X-AOWIS-Bundle-Head")
          != std::string::npos, "bundle headers exposed");
    auto other = client.Get("/dvmdb/v1/repository", httplib::Headers{{"Origin", local}});
    check(other && other->status == 200 && other->get_header_value("Access-Control-Allow-Origin") == local,
          "second configured origin");
    const httplib::Headers preflight{
        {"Origin", gui}, {"Access-Control-Request-Method", "POST"},
        {"Access-Control-Request-Headers", "content-type, X-AOWIS-Expected-Repository-Id, "
            "x-aowis-expected-branch-head, x-aowis-remote-repository-id, "
            "x-aowis-remote-branch-id, x-aowis-expected-tracking-head"}};
    auto options = client.Options("/dvmdb/v1/projects", preflight);
    check(options && options->status == 204 && writes == 1 && options->body.empty(), "valid preflight");
    check(options->get_header_value("Access-Control-Allow-Origin") == gui &&
          options->get_header_value("Access-Control-Allow-Methods").find("PATCH") != std::string::npos &&
          options->get_header_value("Access-Control-Allow-Headers").find("X-AOWIS-Remote-Branch-Id") != std::string::npos &&
          options->get_header_value("Vary").find("Access-Control-Request-Headers") != std::string::npos &&
          !options->has_header("Access-Control-Allow-Private-Network"), "preflight headers");
    for (const httplib::Headers& bad : {
        httplib::Headers{{"Origin", gui}, {"Access-Control-Request-Method", "DELETE"}},
        httplib::Headers{{"Origin", gui}, {"Access-Control-Request-Method", "POST"}, {"Access-Control-Request-Headers", "x-foreign"}},
        httplib::Headers{{"Origin", gui}, {"Access-Control-Request-Method", "POST"}, {"Access-Control-Request-Headers", "content-type,"}},
        httplib::Headers{{"Origin", "https://evil.example.org"}, {"Access-Control-Request-Method", "POST"}},
        httplib::Headers{{"Access-Control-Request-Method", "POST"}}}) {
        auto result = client.Options("/dvmdb/v1/projects", bad);
        check(result && result->status == 403 && writes == 1, "invalid preflight");
    }
    auto outside = client.Options("/other", preflight);
    check(outside && outside->status == 403, "preflight outside REST namespace");
    auto write = client.Post("/dvmdb/v1/projects", headers, "{}", "application/json");
    check(write && write->status == 201 && writes == 2 &&
          write->get_header_value("Access-Control-Allow-Origin") == gui, "allowed actual write");
    auto busy = client.Get("/dvmdb/v1/busy", headers);
    check(busy && busy->status == 503 && busy->get_header_value("Access-Control-Allow-Origin") == gui &&
          busy->get_header_value("Access-Control-Expose-Headers").find("Retry-After") != std::string::npos,
          "CORS headers on errors");
    auto missing = client.Get("/dvmdb/v1/missing", headers);
    check(missing && missing->status == 404 && missing->get_header_value("Access-Control-Allow-Origin") == gui,
          "CORS on route miss");
}
} // namespace

int main() {
    try {
        validation();
        exercise(false);
        exercise(true);
        std::cout << "Browser CORS policy tests passed\n";
        return 0;
    } catch (const std::exception& failure) {
        std::cerr << failure.what() << '\n';
        return 1;
    }
}
