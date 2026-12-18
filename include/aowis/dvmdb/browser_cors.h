#pragma once

#include <string>
#include <vector>

namespace httplib { class Server; }

namespace aowis::dvmdb::http {
// An empty allowlist denies requests carrying Origin; native clients without
// Origin remain supported. These are browser-origin checks, not authentication.
using BrowserOrigins = std::vector<std::string>;

// Validate exact serialized HTTP(S) origins at startup. Throws on unsafe or
// malformed entries, including wildcards and opaque ("null") origins.
void validateBrowserOrigins(const BrowserOrigins& origins);

// Installs the pre-routing rejection/preflight gate and final response headers.
// Other routes and pre-request body limits are unaffected.
void configureBrowserCors(httplib::Server& server, BrowserOrigins origins);
} // namespace aowis::dvmdb::http
