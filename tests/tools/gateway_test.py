#!/usr/bin/env python3
"""CPU-only tests for the monitor's one-endpoint gateway in front of several Gufo servers."""

import http.client
import http.server
import json
from pathlib import Path
import socket
import socketserver
import sys
import threading
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/monitor"))
import gateway  # noqa: E402


class Upstream(socketserver.ThreadingMixIn, http.server.HTTPServer):
    """A fake `gufo serve llm`: lists `models` (the "limited" key sees only the first) and
    answers chat requests with its own name, streaming them when asked."""

    daemon_threads = True

    def __init__(self, name, models):
        super().__init__(("127.0.0.1", 0), UpstreamHandler)
        self.name = name
        self.models = models
        self.release = threading.Event()  # a stream's second event waits for it
        self.seen = []

    @property
    def base(self):
        return f"http://127.0.0.1:{self.server_address[1]}"


class UpstreamHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, format, *args):
        pass

    def _send(self, status, payload):
        body = json.dumps(payload).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        authorization = self.headers.get("Authorization")
        if authorization is None:
            return self._send(401, {"error": {"code": "invalid_api_key"}})
        models = self.server.models[:1] if authorization == "Bearer limited" else self.server.models
        self._send(200, {"object": "list", "data": [{"id": model, "object": "model"} for model in models]})

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.server.seen.append((self.path, self.headers.get("Authorization"), request["model"]))
        if request["model"] == "refused":
            return self._send(400, {"error": {"message": "refused by the server"}})
        if not request.get("stream"):
            return self._send(200, {"server": self.server.name, "model": request["model"]})
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Transfer-Encoding", "chunked")
        self.end_headers()
        for index, payload in enumerate((b'data: {"n":1}\n\n', b'data: {"n":2}\n\n', b"data: [DONE]\n\n")):
            if index == 1:
                self.server.release.wait(5)
            self.wfile.write(b"%x\r\n%s\r\n" % (len(payload), payload))
            self.wfile.flush()
        self.wfile.write(b"0\r\n\r\n")


def free_port():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


class GatewayTest(unittest.TestCase):
    def setUp(self):
        self.qwen = Upstream("qwen", ["qwen4", "qwen4-sub", "refused"])
        self.glimmer = Upstream("glimmer", ["glimmer", "qwen4"])  # qwen4 here too: the first server keeps it
        dead = f"http://127.0.0.1:{free_port()}"  # a stopped profile's port
        self.servers = [self.qwen, self.glimmer]
        bases = [self.qwen.base, dead, self.glimmer.base, self.qwen.base]
        self.gateway = gateway.GatewayServer(("127.0.0.1", 0), gateway.Gateway(lambda: bases))
        self.servers.append(self.gateway)
        for server in self.servers:
            threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(self.stop)

    def stop(self):
        for server in self.servers:
            server.shutdown()
            server.server_close()

    def request(self, method, path, payload=None, key="owner"):
        connection = http.client.HTTPConnection("127.0.0.1", self.gateway.server_address[1], timeout=10)
        self.addCleanup(connection.close)
        headers = {"Authorization": f"Bearer {key}"} if key else {}
        body = None
        if payload is not None:
            body = json.dumps(payload).encode()
            headers["Content-Type"] = "application/json"
        connection.request(method, path, body=body, headers=headers)
        return connection.getresponse()

    def test_lists_every_running_servers_models_once_for_the_clients_key(self):
        response = self.request("GET", "/v1/models")
        self.assertEqual(response.status, 200)
        listed = [model["id"] for model in json.loads(response.read())["data"]]
        self.assertEqual(listed, ["qwen4", "qwen4-sub", "refused", "glimmer"])
        limited = json.loads(self.request("GET", "/v1/models", key="limited").read())["data"]
        self.assertEqual([model["id"] for model in limited], ["qwen4", "glimmer"])
        self.assertEqual(json.loads(self.request("GET", "/v1/models", key=None).read())["data"], [])

    def test_routes_by_model_and_forwards_the_key(self):
        for model, server in (("qwen4-sub", "qwen"), ("glimmer", "glimmer"), ("qwen4", "qwen")):
            response = self.request("POST", "/v1/chat/completions", {"model": model, "messages": []})
            self.assertEqual(response.status, 200)
            self.assertEqual(json.loads(response.read()), {"server": server, "model": model})
        self.assertEqual(self.glimmer.seen, [("/v1/chat/completions", "Bearer owner", "glimmer")])

    def test_upstream_errors_pass_through_and_unknown_models_are_refused(self):
        refused = self.request("POST", "/v1/chat/completions", {"model": "refused"})
        self.assertEqual((refused.status, json.loads(refused.read())["error"]["message"]),
                         (400, "refused by the server"))
        unknown = self.request("POST", "/v1/chat/completions", {"model": "nope"})
        self.assertEqual((unknown.status, json.loads(unknown.read())["error"]["code"]),
                         (404, "model_not_found"))
        unnamed = self.request("POST", "/v1/chat/completions", {"messages": []})
        self.assertEqual((unnamed.status, json.loads(unnamed.read())["error"]["code"]),
                         (400, "model_required"))

    def test_streams_each_event_as_it_arrives(self):
        response = self.request("POST", "/v1/chat/completions", {"model": "glimmer", "stream": True})
        self.assertEqual(response.getheader("Content-Type"), "text/event-stream")
        # The upstream holds its second event until the first has reached the client.
        self.assertEqual(response.readline(), b'data: {"n":1}\n')
        self.glimmer.release.set()
        self.assertEqual(response.read(), b'\ndata: {"n":2}\n\ndata: [DONE]\n\n')

    def test_a_stopped_servers_model_is_unknown_once_its_route_is_stale(self):
        self.assertEqual(self.request("POST", "/v1/chat/completions", {"model": "glimmer"}).status, 200)
        self.glimmer.shutdown()
        self.glimmer.server_close()
        self.servers.remove(self.glimmer)
        with mock.patch.object(gateway, "ROUTE_TTL", 0.0):
            response = self.request("POST", "/v1/chat/completions", {"model": "glimmer"})
            self.assertEqual((response.status, json.loads(response.read())["error"]["code"]),
                             (404, "model_not_found"))
            # The rest still routes.
            self.assertEqual(self.request("POST", "/v1/chat/completions", {"model": "qwen4"}).status, 200)

    def test_another_keys_refresh_between_a_listing_and_its_route_changes_nothing(self):
        router = self.gateway.gateway
        discover = router._discover
        refusals = []

        def interleaved(authorization):
            found = discover(authorization)
            if authorization == "Bearer owner":
                # Another request, whose key does not see qwen4-sub, refreshes right here.
                refusals.append(router.route("qwen4-sub", "Bearer limited"))
            return found

        with mock.patch.object(gateway, "ROUTE_TTL", 0.0), \
                mock.patch.object(router, "_discover", interleaved):
            self.assertEqual(router.route("qwen4-sub", "Bearer owner"), self.qwen.base)
        self.assertEqual(refusals, [None])


if __name__ == "__main__":
    unittest.main()
