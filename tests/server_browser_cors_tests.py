#!/usr/bin/env python3
"""Exercise the actual DVMDB daemon, its origin configuration, and REST writes."""

import argparse
import http.client
import json
from pathlib import Path
import subprocess
import tempfile
import time

from server_default_data_root_tests import unused_local_port

GUI = "https://controller.example.org"
OTHER = "http://aowis-server-gui-dist.localhost"
EVIL = "https://untrusted.example.org"
PREFIX = "/dvmdb/v1"


def check(ok, message):
    if not ok:
        raise AssertionError(message)


def run_server(server, base, name, ini_text, cli, origins):
    config = base / (name + ".ini")
    config.write_text(ini_text, encoding="utf-8")
    port = unused_local_port()
    root = base / name
    cmd = [str(server), "--config", str(config), "--bind", "127.0.0.1",
           "--port", str(port), "--data-root", str(root), "--worker-threads", "2"] + cli
    process = subprocess.Popen(cmd, cwd=base, stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def call(method, route, headers=None, body=None):
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
        try:
            conn.request(method, PREFIX + route, body=body, headers=headers or {})
            response = conn.getresponse()
            return response.status, {key.lower(): val for key, val in response.getheaders()}, response.read()
        finally:
            conn.close()

    def post(origin, name, content_type="application/json"):
        headers = {"Content-Type": content_type}
        if origin is not None:
            headers["Origin"] = origin
        return call("POST", "/projects", headers, json.dumps({"name": name, "unborn": True}))

    try:
        until = time.monotonic() + 10
        while time.monotonic() < until:
            check(process.poll() is None, "server exited during startup")
            try:
                if call("GET", "/ready")[0] == 200:
                    break
            except OSError:
                time.sleep(0.05)
        else:
            raise AssertionError("server not ready")

        status, headers, body = call("GET", "/repository")
        check(status == 200 and "repositoryId" in json.loads(body), "native probe")
        check("access-control-allow-origin" not in headers and "Origin" in headers["vary"],
              "native response must vary by Origin, not grant CORS")
        for origin in [GUI, OTHER, EVIL, "null"]:
            status, headers, body = call("GET", "/repository", {"Origin": origin})
            if origin in origins:
                check(status == 200 and headers.get("access-control-allow-origin") == origin,
                      "matching origin must receive identity and exact allow-origin")
            else:
                check(status == 403 and "access-control-allow-origin" not in headers,
                      "unlisted origin reached repository")
                # A cross-origin text/plain POST must be rejected before the
                # normal JSON parser and storage handler, not just hidden.
                status, _, body = post(origin, "must not exist", "text/plain")
                check(status == 403 and json.loads(body)["error"]["code"] == "cors_forbidden",
                      "unlisted simple write was not stopped at origin gate")
        check(json.loads(call("GET", "/projects")[2])["projects"] == [], "forbidden write mutated catalogue")
        for index, origin in enumerate(origins):
            status, headers, body = call("OPTIONS", "/projects", {
                "Origin": origin, "Access-Control-Request-Method": "POST",
                "Access-Control-Request-Headers": "content-type,x-aowis-expected-repository-id"})
            check(status == 204 and not body and headers.get("access-control-allow-origin") == origin,
                  "production preflight failed")
            check("x-aowis-expected-repository-id" in headers["access-control-allow-headers"].lower(),
                  "repository pin request header not permitted")
            check("access-control-allow-credentials" not in headers, "unexpected cookie permission")
            status, headers, _ = post(origin, f"browser-{index}")
            check(status == 201 and headers.get("access-control-allow-origin") == origin, "allowed REST write")
        check(post(None, "native")[0] == 201, "native writes broken")
        check(len(json.loads(call("GET", "/projects")[2])["projects"]) == len(origins) + 1,
              "unexpected catalogue state")
    finally:
        if process.poll() is None:
            process.terminate()
        try:
            output, errors = process.communicate(timeout=6)
        except subprocess.TimeoutExpired:
            process.kill()
            output, errors = process.communicate(timeout=3)
            raise AssertionError("daemon did not stop cleanly")
        check(process.returncode == 0, f"server exit: {output!r} {errors!r}")


def main(server):
    with tempfile.TemporaryDirectory(prefix="aowis-cors-") as directory:
        base = Path(directory)
        run_server(server, base, "default", "", [], [])
        run_server(server, base, "single", f"[cors]\nallowed_origins={GUI}\n", [], [GUI])
        ini = f"[cors]\nallowed_origins={GUI},{OTHER}\n"
        run_server(server, base, "multi", ini, [], [GUI, OTHER])
        run_server(server, base, "override", ini, ["--cors-allow-origin", OTHER], [OTHER])
        for number, bad in enumerate(["*", "null", GUI + "/", GUI + "," + GUI]):
            config = base / "invalid.ini"
            config.write_text(f"[cors]\nallowed_origins={bad}\n", encoding="utf-8")
            root = base / f"invalid-{number}"
            result = subprocess.run([str(server), "--config", str(config), "--data-root", str(root)],
                                    cwd=base, capture_output=True, timeout=5)
            check(result.returncode == 2 and b"CORS origin" in result.stderr and not root.exists(),
                  f"invalid origin started or created storage: {bad}: {result.stderr!r}")
    print("DVMDB daemon browser origin configuration and REST write tests passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--server", required=True, type=Path)
    main(parser.parse_args().server.resolve())
