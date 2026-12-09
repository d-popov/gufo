"""Local-only model catalog and allowlisted systemd user service operations."""

from collections import deque
import json
import os
from pathlib import Path
import re
import selectors
import signal
import subprocess
import threading
import time
import uuid


_PROFILE_ID = re.compile(r"[A-Za-z0-9][A-Za-z0-9_.-]*")
_MODEL_ID = re.compile(r"[a-z0-9][a-z0-9._-]*")  # The native CLI's declared-ID syntax.
_UNIT_PART = r"(?:[A-Za-z0-9:_.-]|\\x[0-9a-f]{2})+"
_UNIT_NAME = re.compile(rf"{_UNIT_PART}(?:@{_UNIT_PART})?\.service")
_SYSTEMCTL = ("systemctl", "--user", "--no-pager", "--no-ask-password")
_UNIT_STATES = {"active", "inactive", "failed", "activating", "deactivating",
                "reloading", "maintenance", "refreshing"}
_STEADY_STATES = {"active", "inactive", "failed"}
_PENDING = {"queued", "running"}
_QUERY_TIMEOUT = 2.0
_QUERY_BYTES = 4 << 20
_OUTPUT_BYTES = 8 << 10
_MAX_JOBS = 32
_CANCEL_GRACE = 1.0
_POLL_INTERVAL = 0.1


class ManagementError(Exception):
    def __init__(self, status, message):
        super().__init__(message)
        self.status = status
        self.message = message


def _unique_members(pairs):
    members = {}
    for key, value in pairs:
        if key in members:
            raise ValueError(f"duplicate JSON field {key!r}")
        members[key] = value
    return members


def _configuration(path):
    try:
        data = json.loads(Path(path).read_text(encoding="utf-8"), object_pairs_hook=_unique_members)
    except (OSError, ValueError, RecursionError) as error:
        raise ManagementError(400, f"cannot read management configuration: {error}") from error
    if not isinstance(data, dict) or data.keys() != {"gufo_command", "profiles"}:
        raise ManagementError(400, "management configuration requires gufo_command and profiles")
    command = data["gufo_command"]
    if (not isinstance(command, list) or not command or not all(
            isinstance(arg, str) and not re.search(r"[\x00\ud800-\udfff]", arg) for arg in command)
            or not os.path.isabs(command[0])):
        raise ManagementError(400, "gufo_command must be an argv array with an absolute executable")
    profiles = {}
    units = set()
    if not isinstance(data["profiles"], list):
        raise ManagementError(400, "profiles must be an array")
    for row in data["profiles"]:
        if not isinstance(row, dict) or row.keys() != {"id", "label", "unit"}:
            raise ManagementError(400, "each profile requires id, label and unit")
        name, label, unit = row["id"], row["label"], row["unit"]
        if not isinstance(name, str) or not _PROFILE_ID.fullmatch(name):
            raise ManagementError(400, "profile ids must be simple ASCII identifiers")
        if not isinstance(label, str) or not label.strip() or not label.isprintable():
            raise ManagementError(400, "profile labels must be nonempty printable strings")
        if (not isinstance(unit, str) or len(unit) > 255 or unit.startswith("-")
                or not _UNIT_NAME.fullmatch(unit)):
            raise ManagementError(400, "profile units must name systemd .service units")
        if name in profiles or unit in units:
            raise ManagementError(400, "profile ids and units must be unique")
        profiles[name] = (label, unit)
        units.add(unit)
    return tuple(command), profiles


def _tail(buffer, chunk):
    buffer.extend(chunk)
    del buffer[:-_OUTPUT_BYTES]


def _signal(process, signum, group):
    try:
        if group:
            os.killpg(process.pid, signum)
        else:
            process.send_signal(signum)
    except ProcessLookupError:
        pass


def _command(argv, consume, *, timeout=None, cancel=None):
    """Drain pipes without retaining unbounded output or waiting on inherited pipes."""
    if cancel is not None and cancel.is_set():
        return -signal.SIGTERM, True
    group = timeout is not None or cancel is not None
    separate = timeout is not None
    with subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE if separate else subprocess.STDOUT,
                          start_new_session=group) as process, selectors.DefaultSelector() as streams:
        deadline = time.monotonic() + timeout if timeout is not None else None
        cancelled = False
        kill_at = None
        exited_at = None
        try:
            streams.register(process.stdout, selectors.EVENT_READ, False)
            if separate:
                streams.register(process.stderr, selectors.EVENT_READ, True)
            while True:
                now = time.monotonic()
                if deadline is not None and now >= deadline:
                    raise RuntimeError(f"command timed out after {timeout:g}s")
                if cancel is not None and not cancelled and cancel.is_set() and process.poll() is None:
                    _signal(process, signal.SIGTERM, group)
                    cancelled = True
                    kill_at = now + _CANCEL_GRACE
                if kill_at is not None and now >= kill_at:
                    _signal(process, signal.SIGKILL, group)
                    kill_at = None
                # During cancellation keep the group leader unreaped until escalation,
                # even if it exits before a child that ignored SIGTERM.
                running = kill_at is not None or process.poll() is None
                if running:
                    wait = _POLL_INTERVAL
                else:
                    # Drain the final pipe data, but do not wait indefinitely
                    # for a descendant that inherited the command's pipes.
                    if exited_at is None:
                        exited_at = now
                    elif now - exited_at >= _POLL_INTERVAL:
                        return process.returncode, cancelled
                    wait = 0
                ready = streams.select(wait) if streams.get_map() else ()
                if not ready and not running:
                    return process.returncode, cancelled
                if not streams.get_map():
                    time.sleep(wait)
                for key, _ in ready:
                    chunk = os.read(key.fd, _OUTPUT_BYTES)
                    if chunk:
                        consume(key.data, chunk)
                    else:
                        streams.unregister(key.fileobj)
        except BaseException:
            if process.returncode is None:
                _signal(process, signal.SIGKILL, group)
            raise


def _query(argv):
    stdout, stderr = bytearray(), bytearray()

    def consume(error, chunk):
        if error:
            _tail(stderr, chunk)
        else:
            stdout.extend(chunk)
            if len(stdout) > _QUERY_BYTES:
                raise RuntimeError("command output exceeded the limit")

    code, _ = _command(argv, consume, timeout=_QUERY_TIMEOUT)
    return code, stdout, stderr.decode("utf-8", errors="replace").strip()


def _model_id(value):
    return _MODEL_ID.fullmatch(value) and ".." not in value


def _catalog_rows(stdout):
    data = json.loads(stdout)
    if not isinstance(data, dict) or not isinstance(data.get("models"), list):
        raise ValueError("expected a models array")
    rows = []
    for row in data["models"]:
        if not isinstance(row, dict) or not all(isinstance(row.get(key), str) for key in (
                "id", "description", "status", "extensionStatus")):
            raise ValueError("invalid model in the catalog")
        size = row.get("defaultBytes", 0)  # Installed-only rows have no catalog size.
        if type(size) is float and size.is_integer():
            size = int(size)
        if type(size) is not int or size < 0 or type(row.get("downloadable")) is not bool:
            raise ValueError("invalid model metadata in the catalog")
        downloadable = (row["downloadable"] and row["extensionStatus"] in ("built-in", "installed")
                        and bool(_model_id(row["id"])))
        rows.append({"id": row["id"], "description": row["description"], "status": row["status"],
                     "downloadable": downloadable, "defaultBytes": size,
                     "extensionStatus": row["extensionStatus"]})
    problems = data.get("problems", [])
    if not isinstance(problems, list) or not all(isinstance(problem, str) for problem in problems):
        raise ValueError("invalid problems in the catalog")
    return rows, "\n".join(problems)[:_OUTPUT_BYTES]


class _Job:
    def __init__(self, action, target):
        self.id = uuid.uuid4().hex
        self.action = action
        self.target = target
        self.state = "queued"
        self.output = bytearray()
        self.cancel = threading.Event()

    def snapshot(self):
        return {"id": self.id, "action": self.action, "target": self.target, "state": self.state,
                "output": self.output.decode("utf-8", errors="replace")}


class Management:
    def __init__(self, config_path):
        self._gufo_command, self._profiles = _configuration(config_path)
        self._lock = threading.Lock()
        self._jobs = deque(maxlen=_MAX_JOBS)

    def _catalog(self):
        try:
            code, out, error = _query((*self._gufo_command, "model", "list", "--json"))
            if code:
                raise RuntimeError(error or f"exited with code {code}")
            return _catalog_rows(out)
        except (OSError, ValueError, RuntimeError) as error:
            return None, f"gufo model list: {error}"

    def _profile_states(self):
        states = {name: "unknown" for name in self._profiles}
        if not states:
            return states
        by_unit = {unit: name for name, (_, unit) in self._profiles.items()}
        try:
            _, out, _ = _query((*_SYSTEMCTL, "show", "--property=Id,LoadState,ActiveState", "--", *by_unit))
        except (OSError, RuntimeError):
            return states
        for block in out.decode("utf-8", errors="replace").split("\n\n"):
            properties = dict(line.split("=", 1) for line in block.splitlines() if "=" in line)
            # Id is the canonical name. Don't operate on aliases or unresolved units.
            name = by_unit.get(properties.get("Id"))
            state = properties.get("ActiveState")
            if name is not None and properties.get("LoadState") == "loaded" and state in _UNIT_STATES:
                states[name] = state
        return states

    def status(self):
        with self._lock:
            jobs = [job.snapshot() for job in self._jobs]
        states = self._profile_states()
        models, error = self._catalog()
        state = {"profiles": [{"id": name, "label": label, "state": states[name]}
                              for name, (label, _) in self._profiles.items()],
                 "models": models or [], "jobs": jobs}
        if error:
            state["catalog_error"] = error
        return state

    def _check_idle(self):
        if self._jobs and self._jobs[0].state in _PENDING:
            raise ManagementError(409, "another management operation is in progress")

    def submit(self, action, target):
        if action not in ("start", "stop", "install", "cancel") or not isinstance(target, str) or not target:
            raise ManagementError(400, "invalid management action or target")
        if action == "cancel":
            with self._lock:
                job = next((job for job in self._jobs if job.id == target), None)
                if job is None:
                    raise ManagementError(404, "unknown job")
                if job.action != "install" or job.state not in _PENDING:
                    raise ManagementError(409, "only a pending install can be cancelled")
                job.cancel.set()
                return job.id
        if action == "install":
            if not _model_id(target):
                raise ManagementError(404, "unknown catalog model")
            with self._lock:
                self._check_idle()
            rows, error = self._catalog()
            if rows is None:
                raise ManagementError(503, error)
            offered = [row for row in rows if row["id"] == target]
            if not offered:
                raise ManagementError(404, "unknown catalog model")
            if not any(row["downloadable"] for row in offered):
                raise ManagementError(409, "catalog model is not downloadable")
        elif target not in self._profiles:
            raise ManagementError(404, "unknown serving profile")
        with self._lock:
            self._check_idle()
            job = _Job(action, target)
            worker = threading.Thread(target=self._work, args=(job,), daemon=True, name="gufo-management")
            try:
                worker.start()
            except RuntimeError as error:
                raise ManagementError(503, "cannot start management worker") from error
            self._jobs.appendleft(job)
            return job.id

    def _output(self, job, chunk):
        with self._lock:
            _tail(job.output, chunk)

    def _unit_action(self, job, action, target):
        label, unit = self._profiles[target]
        self._output(job, f"{action.capitalize()} {label} ({unit})\n".encode())
        code, _ = _command((*_SYSTEMCTL, action, "--", unit),
                           lambda _, chunk: self._output(job, chunk))
        if code:
            raise RuntimeError(f"systemctl {action} {unit} exited with code {code}")

    def _serve(self, job):
        target = job.target
        states = self._profile_states()
        required = (target,) if job.action == "stop" else self._profiles
        for profile in required:
            if states[profile] not in _STEADY_STATES:
                raise RuntimeError(f"{profile} is {states[profile]}; cannot {job.action} {target}")
        if job.action == "start":
            others = [name for name, state in states.items() if name != target and state == "active"]
            for name in others:
                self._unit_action(job, "stop", name)
            if others:
                for name, state in self._profile_states().items():
                    if (name != target and state not in ("inactive", "failed")) or (
                            name == target and state not in _STEADY_STATES):
                        raise RuntimeError(f"{name} is {state}; cannot start {target}")
        self._unit_action(job, job.action, target)
        states = self._profile_states()
        state = states[target]
        expected = "active" if job.action == "start" else "inactive"
        if state != expected:
            raise RuntimeError(f"{target} is {state} after {job.action}; expected {expected}")
        if job.action == "start":
            for name, state in states.items():
                if name != target and state not in ("inactive", "failed"):
                    raise RuntimeError(f"{name} is {state} after starting {target}")

    def _work(self, job):
        with self._lock:
            if job.cancel.is_set():
                job.state = "cancelled"
                return
            job.state = "running"
        state = "failed"
        try:
            if job.action == "install":
                code, cancelled = _command((*self._gufo_command, "model", "install", job.target),
                                           lambda _, chunk: self._output(job, chunk), cancel=job.cancel)
                if not code:
                    state = "succeeded"
                elif cancelled:
                    state = "cancelled"
                else:
                    raise RuntimeError(f"gufo model install exited with code {code}")
            else:
                self._serve(job)
                state = "succeeded"
        except (OSError, RuntimeError) as error:
            self._output(job, f"\n{error}\n".encode("utf-8", errors="replace"))
        finally:
            with self._lock:
                job.state = state
