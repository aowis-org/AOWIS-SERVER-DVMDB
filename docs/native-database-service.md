# Running the DVMDB HTTP service

`aowis-server-dvmdb` serves every project of one storage root over plain HTTP
on a configurable address and port. It is a thin adapter over
`aowis::dvmdb::ProjectService`; the routes and payloads are in the
[OpenAPI contract](dvmdb-http-api.yaml) and the [REST guide](rest-api-design.md).
For backups, recovery and maintenance see [operations](operations.md).

**There is no TLS, authentication or authorization.** Keep the listener on
localhost or a trusted network.

## Quick start

```bash
./compile_linux.sh                 # build Release and start the server in the foreground
curl -fsS http://127.0.0.1:8755/dvmdb/v1/ready      # {"status":"ready"}
curl -fsS http://127.0.0.1:8755/dvmdb/v1/projects   # {"projects":[]} on a new root
```

`./compile_linux.sh --build-only` builds without starting anything. The script
starts the server only if configuration, the full build and the server target
all succeeded, so a failed build never falls back to an older binary.

The listen address, port and storage root can be chosen when starting through
the script; they are passed to the server as `--bind` / `--port` /
`--data-root` and take precedence over `aowis-server-dvmdb.ini` (defaults
`127.0.0.1:8755` and the [storage root](#storage-root) order below):

| Option | Meaning |
| --- | --- |
| `--listen-address ADDRESS` | numeric IPv4/IPv6 address, e.g. `0.0.0.0`, `::`, `::1` |
| `--listen-address ADDRESS:PORT` | IPv4 with port, e.g. `0.0.0.0:9000` |
| `--listen-address [IPv6]:PORT` | IPv6 with port, e.g. `[::]:9000` |
| `--listen-port PORT` | port only (1..65535) |
| `--data-root DIR` | project storage root; relative to the current directory, `~/` is the home directory |

`--option=value` works too. A port given both in the address and with
`--listen-port`, an invalid address or port, or listen options together with
`--build-only` are refused before anything is built. `--data-root` selects
the root even when a leftover `./aowis-dvmdb-data` exists in the checkout
(e.g. `--data-root ~/.local/share/aowis-dvmdb` for the default). Listening on `0.0.0.0` or
`::` exposes the unauthenticated HTTP API to the network: only on a trusted
network or behind a firewall/VPN.
`SIGINT`/`SIGTERM` closes the listener and lets running requests finish.

## Storage root

The root is chosen in this order:

1. `--data-root DIR`
2. `[storage] root=` in the INI file
3. `./aowis-dvmdb-data`, if it exists in the working directory
4. `$XDG_DATA_HOME/aowis-dvmdb/` (normally `~/.local/share/aowis-dvmdb/`)

The server prints `DVMDB storage root: <path>` at startup. Roots are never
moved or merged automatically; if both 3 and 4 exist, 3 wins and the other is
reported. An empty project list usually means the wrong root, not lost data.
Only one process can own a root (`catalogue.lock`); a second server, or an
embedded library instance on the same root, fails to start with a conflict.

## Configuration

Options on the command line override the INI file (`-c FILE`, default
`aowis-server-dvmdb.ini` in the working directory). The table shows the
*executable's fallback* when no INI value or CLI override is provided.
The shipped deployment INI used by the Debian and manual **systemd units**
instead sets `[server] bind=0.0.0.0` (all IPv4 interfaces), port 8755.

| INI key | Option | Default | Range / meaning |
|---|---|---|---|
| `[server] bind` | `-b`, `--bind` | `127.0.0.1` | numeric IPv4 or IPv6 address |
| `[server] port` | `-p`, `--port` | `8755` | 1–65535 |
| `[server] worker_threads` | `--worker-threads` | `8` | 1–256 HTTP workers; up to 16 queued connections per worker, further ones are closed |
| `[server] max_pending_per_project` | `--max-pending-per-project` | half the workers | 1–workers; operations of one project that may run or wait; beyond that 503 `busy` |
| `[cors] allowed_origins` | `--cors-allow-origin` (repeatable) | none | exact browser GUI origin allowlist (comma-separated in INI); CLI replaces the INI list |
| `[storage] root` | `-d`, `--data-root` | see above | storage root |
| `[storage] max_internal_scratch_mib` | `--max-internal-scratch-mib` | `1024` | 1–16384; process-wide cap on import/export/verification scratch; beyond that 503 `scratch_busy` |
| `[sync] max_transfer_mib` | `--sync-max-mib` | `32` | 1–256; largest bundle upload or download |
| `[sync] max_objects` | `--sync-max-objects` | `100000` | 1–1,000,000 objects per bundle |
| `[sync] max_object_mib` | `--sync-max-object-mib` | `8` | 1–64, at most `max_transfer_mib` |
| `[sync] max_inflight_mib` | `--sync-max-inflight-mib` | max(128, 2 × transfer) | transfer..4096; sum of reserved transfer staging over all projects; beyond that 503 `staging_busy` |
| `[logging] file` | `--log-file` | stderr | append diagnostics to a file |

Invalid values stop the server with exit code 2.

### Browser GUI access (CORS)

A WebAssembly Controller is a browser application. If its URL differs from
the DVMDB endpoint in scheme, hostname or port, browser CORS rules apply.
Configure the **GUI's origin**, not the database URL, on each DVMDB server
that should be accessible from that GUI:

```ini
[cors]
allowed_origins=https://controller.example.org,https://operator.example.org
```

Use the origin exactly as the browser serializes it: lowercase HTTP(S)
scheme and host, optional non-default port, no path or trailing slash.
Wildcard, opaque (`null`), duplicate and malformed entries are rejected
at startup. An empty list (the default) permits native HTTP clients without
an Origin header, but rejects requests carrying an Origin header, including
otherwise same-origin browser writes. Explicitly list each authorized GUI
origin even when a reverse proxy serves both GUI and API under one origin.
Restart the DVMDB service after editing its INI. Repeated
`--cors-allow-origin ORIGIN` options on the executable replace the INI list.
For a checkout, the INI read by `./compile_linux.sh` is
`aowis-server-dvmdb.ini` in the repository root; the packaged systemd units
read `/etc/aowis/aowis-server-dvmdb.ini`.

The service rejects a non-allowlisted Origin **before routing**, not merely
by omitting response headers, so cross-origin simple writes cannot reach
the storage handlers. Allowed origins receive exact
`Access-Control-Allow-Origin` and `Vary: Origin` on successful and error
responses. OPTIONS preflight accepts GET, HEAD, POST and PATCH in the
DVMDB API namespace, with explicit JSON/transfer headers (including AOWIS
repository identity and expected-head headers). Bundle response headers
and Retry-After are exposed to browser clients. Preflight permissions are
cached for up to 300 seconds; every actual request is still checked.
No wildcard or cookie-credential CORS permission is issued.
Authorization is permitted as a request header for future bearer-token
integration, but the server does not validate tokens yet.

Verify the deployed URL with the actual GUI origin:

```bash
curl -i -H 'Origin: https://controller.example.org' \
  https://dvmdb.example.org:8443/dvmdb/v1/repository
curl -i -X OPTIONS \
  -H 'Origin: https://controller.example.org' \
  -H 'Access-Control-Request-Method: POST' \
  -H 'Access-Control-Request-Headers: content-type,x-aowis-expected-repository-id' \
  https://dvmdb.example.org:8443/dvmdb/v1/projects
```

Expect 200 and 204 respectively, both with the exact allow-origin header;
an unlisted Origin must receive 403 without the allow-origin header.

**Deployment boundary:** CORS is not authentication or authorization.
Native clients can omit or forge Origin. The allowlist does not make an
unauthenticated writable repository safe for public access, nor is it a
complete CSRF or DNS-rebinding defense. For production, serve both GUI and
database endpoint over trusted HTTPS (using TLS termination for DVMDB),
restrict backend reachability and enforce authentication/authorization at the
deployment boundary until DVMDB has native access control. Preserve the
Origin header through the reverse proxy; let DVMDB answer OPTIONS and do
not independently add CORS headers. Browser mixed-content and local-network
access restrictions are separate from CORS and must also be respected.

### Request limits

| Request | Limit |
|---|---|
| JSON bodies for projects, branches, role, drafts, leases, release, discard, initialize-network | 16 KiB |
| Merge requests, local Commit and revision display-message updates | 256 KiB |
| Draft saves/imports, network saves, entity edits, model commits | 8 MiB |
| Bundle upload | `max_transfer_mib` |
| Changes per batch, events per Save, merge choices | 128 |
| History, revision graph, draft list page | 1–1000 items |
| Entity ID list | 10,000; diff 1,000 differences |

JSON bodies must declare `Content-Length` (411 otherwise) and are rejected with
413 before the body is read when they are too large. Read timeout 30 s, write
timeout 60 s, keep-alive 10 s.

## Deployment

`deploy/` contains:

* `aowis-server-dvmdb.ini` — production settings (`/var/lib/aowis-dvmdb`);
  install it as `/etc/aowis/aowis-server-dvmdb.ini`. This config makes the
  systemd listener available on `0.0.0.0:8755`; firewall/VPN restrictions
  are essential because DVMDB does not yet authenticate HTTP clients.
* `aowis-server-dvmdb.service` — a hardened systemd unit (dedicated user,
  `StateDirectory=aowis-dvmdb`, read-only system, private tmp, `SIGTERM` with
  60 s stop timeout, journald logging).
* `nginx-aowis-server-dvmdb.conf` — an optional TLS-terminating reverse proxy
  for `/dvmdb/`. Keep `client_max_body_size` equal to `max_transfer_mib`. TLS
  protects the connection only; it does not add access control.

## Health

| Route | Meaning |
|---|---|
| `GET /dvmdb/v1/health` | the process answers (`{"status":"ok"}`) |
| `GET /dvmdb/v1/ready` | the catalogue can be read (`{"status":"ready"}`); 503 when the service refuses work, e.g. after an uncertain publication that requires a restart |
| `GET /dvmdb/v1/repository` | the root's repository UUIDv7 |

When the service opens a project and finds a torn pack tail, it logs how many
bytes were set aside in `recovered-pack-tails/`.

## Errors

Every error response is `{"error": {"code", "message"}}`:

| Status | `code` | Cause |
|---|---|---|
| 400 | `invalid_request` | malformed or unknown fields, invalid UUIDs or names, validation failure |
| 403 | `cors_forbidden` | untrusted browser origin or unsupported preflight |
| 404 | `not_found` | unknown project, branch, revision, draft, network or route |
| 409 | `conflict` | stale expected HEAD, generation, lease or token; ID reused for something else; divergent import |
| 409 | (merge body) | a merge with unresolved conflicts returns the merge result with status 409 |
| 411 | `length_required` | JSON body without `Content-Length` |
| 413 | `limit_exceeded`, `transfer_too_large` | body, batch, result or draft limit exceeded |
| 414 / 431 | `uri_too_long`, `header_too_large` | request line or headers too large |
| 503 | `busy` | the project's operation queue is full (`Retry-After: 1`) |
| 503 | `staging_busy` | all bundle-transfer staging is reserved (`Retry-After: 1`) |
| 503 | `scratch_busy` | the internal scratch cap is reached (`Retry-After: 1`) |
| 503 | `unavailable` | a repository must be reopened, or the service needs a restart |
| 507 | `insufficient_storage` | the filesystem reported ENOSPC or EDQUOT |
| 500 | `internal_error` | corruption, I/O or internal failure |

4xx messages describe the problem. 5xx messages are generic; the details
(paths, errno, corruption) go only to the service log. A 5xx or a lost
response after a write may mean the write happened: read the branch HEAD or the
draft generation before retrying, and use caller-chosen IDs where a route
offers them.
