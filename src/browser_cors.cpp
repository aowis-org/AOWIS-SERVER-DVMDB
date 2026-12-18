#include "aowis/dvmdb/browser_cors.h"

#include <httplib.h>

#include <algorithm>
#include <regex>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace aowis::dvmdb::http {
namespace {
constexpr std::string_view apiPrefix = "/dvmdb/v1/";
constexpr const char* allowedMethods = "GET, HEAD, POST, PATCH";
constexpr const char* exposedHeaders = "Retry-After, X-AOWIS-Bundle-Head, X-AOWIS-Bundle-Complete";
constexpr const char* allowedHeaders =
    "Accept, Content-Type, Authorization, X-AOWIS-Expected-Repository-Id, "
    "X-AOWIS-Expected-Branch-Head, X-AOWIS-Remote-Repository-Id, "
    "X-AOWIS-Remote-Branch-Id, X-AOWIS-Expected-Tracking-Head";

std::string lower(std::string_view value) {
    std::string result(value);
    for (char& ch : result)
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    return result;
}

std::string_view trim(std::string_view value) {
    const auto first = value.find_first_not_of(" \t");
    if (first == std::string_view::npos) return {};
    return value.substr(first, value.find_last_not_of(" \t") - first + 1);
}

bool validOrigin(const std::string& origin) {
    // Match browser serialization, not URLs: no credentials, paths, query,
    // fragments, wildcard hosts, whitespace or implicit default port.
    static const std::regex pattern(
        R"(^(https?)://(\[[0-9a-f:.]+\]|[a-z0-9](?:[a-z0-9.-]*[a-z0-9.])?)(?::([1-9][0-9]{0,4}))?$)");
    std::smatch parts;
    if (origin.size() > 512 || !std::regex_match(origin, parts, pattern)) return false;
    const std::string host = parts[2];
    if (host.front() == '[') {
        unsigned char address[16]{};
        if (::inet_pton(AF_INET6, host.substr(1, host.size() - 2).c_str(), address) != 1)
            return false;
    } else {
        // DNS names (ASCII/punycode), IPv4 literals and localhost. Preserve a
        // final DNS dot, which is significant in an exact browser origin.
        static const std::regex dns(
            R"(^[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?(?:\.[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?)*\.?$)");
        if (host.size() > 254 || !std::regex_match(host, dns)) return false;
    }
    if (parts[3].matched) {
        const int port = std::stoi(parts[3]);
        if (port > 65535 || (parts[1] == "http" && port == 80) ||
            (parts[1] == "https" && port == 443)) return false;
    }
    return true;
}

bool allowedOrigin(const httplib::Request& req, const BrowserOrigins& origins) {
    if (req.get_header_value_count("Origin") != 1) return false;
    const auto origin = req.get_header_value("Origin");
    return std::find(origins.begin(), origins.end(), origin) != origins.end();
}

bool allowedMethod(const std::string& method) {
    return method == "GET" || method == "HEAD" || method == "POST" || method == "PATCH";
}

bool allowedRequestHeaders(const httplib::Request& req) {
    const auto count = req.get_header_value_count("Access-Control-Request-Headers");
    if (count == 0) return true;
    if (count != 1) return false;
    static const std::set<std::string> allowed = [] {
        std::set<std::string> result;
        std::string_view names(allowedHeaders);
        while (!names.empty()) {
            const auto comma = names.find(',');
            result.insert(lower(trim(names.substr(0, comma))));
            if (comma == std::string_view::npos) break;
            names.remove_prefix(comma + 1);
        }
        return result;
    }();
    const std::string value = req.get_header_value("Access-Control-Request-Headers");
    std::string_view names(value);
    while (true) {
        const auto comma = names.find(',');
        if (!allowed.contains(lower(trim(names.substr(0, comma))))) return false;
        if (comma == std::string_view::npos) return true;
        names.remove_prefix(comma + 1);
    }
}

using Response = httplib::Server::HandlerResponse;
Response forbidden(httplib::Response& res) {
    res.status = 403;
    res.set_content(R"({"error":{"code":"cors_forbidden","message":"Browser origin or preflight is not permitted"}})",
                    "application/json");
    // A denied write may have an unread body; never drain it for reuse.
    res.set_header("Connection", "close");
    return Response::Handled;
}
} // namespace

void validateBrowserOrigins(const BrowserOrigins& origins) {
    std::set<std::string> unique;
    for (const auto& origin : origins) {
        if (!validOrigin(origin) || !unique.insert(origin).second)
            throw std::invalid_argument("Invalid or duplicate CORS origin; use exact serialized HTTP(S) origins");
    }
}

void configureBrowserCors(httplib::Server& server, BrowserOrigins origins) {
    validateBrowserOrigins(origins);
    server.set_pre_routing_handler([origins](const httplib::Request& req, httplib::Response& res) {
        if (!req.has_header("Origin")) {
            // Ordinary native requests do not participate in CORS.
            if (req.method == "OPTIONS" && req.has_header("Access-Control-Request-Method"))
                return forbidden(res);
            return Response::Unhandled;
        }
        if (!allowedOrigin(req, origins)) return forbidden(res);

        if (req.method != "OPTIONS") return Response::Unhandled;
        if (!req.path.starts_with(apiPrefix) ||
            req.get_header_value_count("Access-Control-Request-Method") != 1 ||
            !allowedMethod(req.get_header_value("Access-Control-Request-Method")) ||
            !allowedRequestHeaders(req))
            return forbidden(res);

        // Preflight is not routed to the application or any storage operation.
        // Do not opt in to cookies, wildcard headers or private-network access.
        res.status = 204;
        res.set_header("Access-Control-Allow-Methods", allowedMethods);
        res.set_header("Access-Control-Allow-Headers", allowedHeaders);
        res.set_header("Access-Control-Max-Age", "300");
        return Response::Handled;
    });
    server.set_post_routing_handler([origins = std::move(origins)](
        const httplib::Request& req, httplib::Response& res) {
        // Also applied to error responses and native requests, so a shared
        // cache cannot reuse a response generated for another origin.
        res.set_header("Vary", req.method == "OPTIONS"
            ? "Origin, Access-Control-Request-Method, Access-Control-Request-Headers"
            : "Origin");
        if (!allowedOrigin(req, origins)) return;
        res.set_header("Access-Control-Allow-Origin", req.get_header_value("Origin"));
        res.set_header("Access-Control-Expose-Headers", exposedHeaders);
    });
}
} // namespace aowis::dvmdb::http
