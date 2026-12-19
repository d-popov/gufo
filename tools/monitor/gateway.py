"""One OpenAI-compatible endpoint for every running Gufo server.

Each `gufo serve llm` process serves its own models on its own port. The gateway lists the
models of all of them at GET /v1/models and sends every other request to the server that
lists the request's `model`. The client's Authorization header goes through unchanged, so
each server's per-key model access still decides what a key sees and may use.
"""

import http.client
import http.server
import json
import socketserver
import threading
import time
import urllib.parse
from concurrent.futures import ThreadPoolExecutor

# Hop-by-hop headers (RFC 9110 section 7.6.1) and those the gateway sets itself.
_HOP = {"connection", "keep-alive", "proxy-authenticate", "proxy-authorization", "te", "trailer",
        "transfer-encoding", "upgrade", "host", "content-length"}
_LISTING = ("/v1/models", "/models")
MAX_BODY = 256 << 20  # base64 images and long prompts; Gufo refuses what it will not take
LIST_TIMEOUT = 3.0
ROUTE_TTL = 30.0  # how long a model stays routed to the server that last listed it


class Gateway:
    """`upstreams` returns the base URLs (http://host:port) to look for models on."""

    def __init__(self, upstreams, request_timeout: float = 3600.0):
        self._upstreams = upstreams
        self.request_timeout = request_timeout
        self._lock = threading.Lock()
        self._routes: dict[str, tuple[str, float]] = {}  # model id -> (base, when listed)

    def bases(self) -> list[str]:
        return list(dict.fromkeys(base.rstrip("/") for base in self._upstreams()))

    def _list_one(self, base: str, authorization: str | None):
        """The models one server lists for this client, or None when it is down or refuses."""
        url = urllib.parse.urlsplit(base)
        connection = http.client.HTTPConnection(url.hostname, url.port, timeout=LIST_TIMEOUT)
        try:
            connection.request("GET", "/v1/models",
                               headers={"Authorization": authorization} if authorization else {})
            response = connection.getresponse()
            body = response.read(16 << 20)
            if response.status != 200:
                return None
            data = json.loads(body).get("data")
            return data if isinstance(data, list) else None
        except (OSError, ValueError, AttributeError, http.client.HTTPException):
            return None
        finally:
            connection.close()

    def _discover(self, authorization: str | None) -> dict[str, tuple[dict, str]]:
        """Every server's listing for this client, merged by ID (the first server to list an ID
        keeps it), each with the server that lists it. Updates the shared routes."""
        bases = self.bases()
        if not bases:
            return {}
        with ThreadPoolExecutor(max_workers=len(bases)) as pool:
            listings = list(pool.map(lambda base: self._list_one(base, authorization), bases))
        found = {}
        for base, listing in zip(bases, listings):
            for model in listing or []:
                if isinstance(model, dict) and isinstance(model.get("id"), str) \
                        and model["id"] not in found:
                    found[model["id"]] = (model, base)
        now = time.monotonic()
        with self._lock:
            for model_id, (_, base) in found.items():
                self._routes[model_id] = (base, now)
        return found

    def models(self, authorization: str | None) -> list[dict]:
        """Every server's listing for this client, merged."""
        return [model for model, _ in self._discover(authorization).values()]

    def route(self, model: str, authorization: str | None) -> str | None:
        """The server that lists `model`, looking again when the last listing is stale."""
        with self._lock:
            known = self._routes.get(model)
        if known and time.monotonic() - known[1] < ROUTE_TTL:
            return known[0]
        # Only this request's own listing counts: a model no running server lists any more is
        # unknown, and another request's listing (another key, a newer state) cannot change
        # the answer. An expired shared route is never used without a new listing.
        found = self._discover(authorization).get(model)
        return found[1] if found else None


class GatewayHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "gufo-gateway"

    def log_message(self, format, *args):  # the servers behind it log every request
        pass

    def _json(self, status: int, payload: dict):
        body = json.dumps(payload).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _error(self, status: int, message: str, code: str):
        self._json(status, {"error": {"message": message, "type": "invalid_request_error",
                                      "code": code}})

    def do_GET(self):
        path = urllib.parse.urlsplit(self.path).path
        if path in _LISTING:
            return self._json(200, {"object": "list", "data": self.server.gateway.models(
                self.headers.get("Authorization"))})
        if path in ("/health", "/v1/health"):
            return self._json(200, {"status": "ok", "servers": len(self.server.gateway.bases())})
        self._error(404, f"the gateway serves /v1/models and model requests, not {path}", "not_found")

    def do_POST(self):
        length = self.headers.get("Content-Length")
        if length is None or not length.isdigit():
            return self._error(411, "Content-Length is required", "length_required")
        if int(length) > MAX_BODY:
            return self._error(413, "request body too large", "request_too_large")
        body = self.rfile.read(int(length))
        authorization = self.headers.get("Authorization")
        try:
            model = json.loads(body).get("model")
        except (ValueError, AttributeError):
            model = None
        if not isinstance(model, str) or not model:
            return self._error(400, "the gateway routes by the request's model; name one",
                               "model_required")
        base = self.server.gateway.route(model, authorization)
        if base is None:
            return self._error(404, f"no running server lists the model {model}", "model_not_found")
        self._forward(base, body)

    def _forward(self, base: str, body: bytes):
        url = urllib.parse.urlsplit(base)
        connection = http.client.HTTPConnection(url.hostname, url.port,
                                                timeout=self.server.gateway.request_timeout)
        headers = {name: value for name, value in self.headers.items() if name.lower() not in _HOP}
        headers["Content-Length"] = str(len(body))
        try:
            connection.request("POST", self.path, body=body, headers=headers)
            response = connection.getresponse()
        except (OSError, http.client.HTTPException):
            connection.close()
            return self._error(502, f"the server at {base} did not answer", "upstream_unreachable")
        try:
            self.send_response(response.status, response.reason)
            for name, value in response.getheaders():
                if name.lower() not in _HOP:
                    self.send_header(name, value)
            sized = response.getheader("Content-Length")
            if sized is not None:
                self.send_header("Content-Length", sized)
            else:
                self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            # read1 returns what has arrived, so streamed events reach the client as they come.
            while chunk := response.read1(64 << 10):
                if sized is not None:
                    self.wfile.write(chunk)
                else:
                    self.wfile.write(b"%x\r\n%s\r\n" % (len(chunk), chunk))
                self.wfile.flush()
            if sized is None:
                self.wfile.write(b"0\r\n\r\n")
        except (OSError, http.client.HTTPException):
            self.close_connection = True  # the client left, or the server broke off mid-answer
        finally:
            connection.close()


class GatewayServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, address, gateway: Gateway):
        super().__init__(address, GatewayHandler)
        self.gateway = gateway
