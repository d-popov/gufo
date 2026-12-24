"""Local-only model catalog and allowlisted systemd user service operations."""

from collections import deque
import json
import os
from pathlib import Path
import re
import selectors
import signal
import subprocess
import sys
import threading
import time
import uuid

_HERE = str(Path(__file__).resolve().parent)
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)
import serving  # noqa: E402


_MODEL_ID = re.compile(r"[a-z0-9][a-z0-9._-]*")  # The native CLI's declared-ID syntax.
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
_RELOAD_TIMEOUT = 15.0
_PODMAN_TIMEOUT = 15.0
_SCAN_TTL = 30.0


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
    if (not isinstance(data, dict) or not {"gufo_command", "runtime"} <= data.keys()
            or not data.keys() <= {"gufo_command", "runtime", "profiles_file"}):
        raise ManagementError(400, "management configuration takes gufo_command, runtime and profiles_file")
    command = data["gufo_command"]
    if (not isinstance(command, list) or not command or not all(
            isinstance(arg, str) and not re.search(r"[\x00\ud800-\udfff]", arg) for arg in command)
            or not os.path.isabs(command[0])):
        raise ManagementError(400, "gufo_command must be an argv array with an absolute executable")
    try:
        runtime = serving.parse_runtime(data["runtime"])
    except serving.ProfileError as error:
        raise ManagementError(400, f"runtime: {error}") from error
    profiles_file = data.get("profiles_file")
    if profiles_file is None:
        profiles_file = Path(path).resolve().with_name("profiles.json")
    elif not isinstance(profiles_file, str) or not os.path.isabs(profiles_file):
        raise ManagementError(400, "profiles_file must be an absolute path")
    return tuple(command), runtime, Path(profiles_file)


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


def _query(argv, timeout=_QUERY_TIMEOUT):
    stdout, stderr = bytearray(), bytearray()

    def consume(error, chunk):
        if error:
            _tail(stderr, chunk)
        else:
            stdout.extend(chunk)
            if len(stdout) > _QUERY_BYTES:
                raise RuntimeError("command output exceeded the limit")

    code, _ = _command(argv, consume, timeout=timeout)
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
        self._gufo_command, self._runtime, self._profiles_path = _configuration(config_path)
        try:
            self._profiles = serving.load_profiles(self._profiles_path, self._runtime)
        except serving.ProfileError as error:
            raise ManagementError(400, str(error)) from error
        self._lock = threading.Lock()
        self._jobs = deque(maxlen=_MAX_JOBS)
        self._found, self._scanned, self._scanning = ([], []), -_SCAN_TTL, False

    def _catalog(self):
        try:
            code, out, error = _query((*self._gufo_command, "model", "list", "--json"))
            if code:
                raise RuntimeError(error or f"exited with code {code}")
            return _catalog_rows(out)
        except (OSError, ValueError, RuntimeError) as error:
            return None, f"gufo model list: {error}"

    def _profile_states(self):
        with self._lock:
            by_unit = {serving.unit_name(profile): name for name, profile in self._profiles.items()}
        states = {name: "unknown" for name in by_unit.values()}
        if not states:
            return states
        try:
            _, out, _ = _query((*_SYSTEMCTL, "show", "--property=Id,LoadState,ActiveState", "--", *by_unit))
        except (OSError, RuntimeError):
            return states
        for block in out.decode("utf-8", errors="replace").split("\n\n"):
            properties = dict(line.split("=", 1) for line in block.splitlines() if "=" in line)
            # Id is the canonical name. Don't operate on aliases or unresolved units.
            name = by_unit.get(properties.get("Id"))
            state = properties.get("ActiveState")
            if name is not None and state in _UNIT_STATES and properties.get("LoadState") in ("loaded", "not-found"):
                # A saved profile whose unit is not written yet is simply stopped.
                states[name] = state if properties["LoadState"] == "loaded" else "inactive"
        return states

    def _scan(self):
        """Model files found under the roots; refreshed in the background so a poll never waits."""
        with self._lock:
            stale = time.monotonic() - self._scanned >= _SCAN_TTL
            if stale and not self._scanning:
                self._scanning = True
                threading.Thread(target=self._rescan, daemon=True, name="gufo-model-scan").start()
            return self._found

    def _rescan(self):
        try:
            found = serving.scan_models(self._runtime)
        except OSError:
            found = ([], [])
        with self._lock:
            self._found, self._scanned, self._scanning = found, time.monotonic(), False

    def _containers(self):
        """Names of the profile containers that exist; empty when podman does not answer in time."""
        try:
            code, out, _ = _query(serving.containers_command(self._runtime))
        except (OSError, RuntimeError):
            return set()
        return set(out.decode("utf-8", errors="replace").split()) if code == 0 else set()

    def status(self):
        with self._lock:
            jobs = [job.snapshot() for job in self._jobs]
            profiles = list(self._profiles.values())
        states = self._profile_states()
        containers = self._containers()
        models, error = self._catalog()
        files, directories = self._scan()
        state = {"profiles": [{**profile, "unit": serving.unit_name(profile), "state": states[profile["id"]],
                               "container": serving.container_name(profile) in containers,
                               "ports": serving.ports(profile), "log": serving.log_path(profile, self._runtime),
                               "command": serving.command_text(profile, self._runtime)}
                              for profile in profiles],
                 "models": models or [], "jobs": jobs, "files": files, "directories": directories,
                 "binaries": list(self._runtime["binaries"]),
                 "llama_binaries": list(self._runtime["llama_binaries"])}
        if error:
            state["catalog_error"] = error
        return state

    def _check_idle(self):
        if self._jobs and self._jobs[0].state in _PENDING:
            raise ManagementError(409, "another management operation is in progress")

    def submit(self, action, target):
        if action not in ("start", "stop", "restart", "install", "cancel") or not isinstance(target, str) or not target:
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
        else:
            with self._lock:
                if target not in self._profiles:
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

    def _profile(self, name):
        with self._lock:
            return self._profiles[name]

    def text_ports(self):
        """The ports of every text-model profile, primary and companion, whether running or not."""
        with self._lock:
            return [port for profile in self._profiles.values() if profile["kind"] == "llm"
                    for port in serving.ports(profile)]

    def active_companion(self):
        """Where the running profile's companion listens and what serves it (`gufo serve llm` or
        llama.cpp), or None when no running profile has one. A starting profile counts too: its
        companion may still be loading. Profiles that share a port cannot run together, so at most
        one such companion runs."""
        states = self._profile_states()
        with self._lock:
            profiles = list(self._profiles.values())
        running = [profile for profile in profiles if profile["kind"] == "llm" and profile["companion"]
                   and states.get(profile["id"]) in ("active", "activating", "reloading")]
        if not running:
            return None
        profile = min(running, key=lambda item: states[item["id"]] != "active")
        companion = profile["companion"]
        target = {"profile": profile["id"], "label": profile["label"], "port": companion["port"]}
        if not serving.is_llama(companion, self._runtime):
            return {**target, "server": "gufo"}
        row = companion["session_classes"][0]
        return {**target, "server": "llama.cpp", "alias": row["name"], "sessions": row["count"],
                "context": row["context"], "key_file": os.path.join(self._runtime["keys_dir"], serving.LLAMA_KEYS)}

    def _conflicts(self, target):
        """Other profiles that publish a port the target needs; they cannot run together."""
        with self._lock:
            needed = set(serving.ports(self._profiles[target]))
            return [name for name, other in self._profiles.items()
                    if name != target and needed & set(serving.ports(other))]

    def _unit_action(self, job, action, target):
        profile = self._profile(target)
        unit = serving.unit_name(profile)
        self._output(job, f"{action.capitalize()} {profile['label']} ({unit})\n".encode())
        code, _ = _command((*_SYSTEMCTL, action, "--", unit),
                           lambda _, chunk: self._output(job, chunk))
        if code:
            raise RuntimeError(f"systemctl {action} {unit} exited with code {code}")

    def _reload(self):
        code, _, error = _query((*_SYSTEMCTL, "daemon-reload"), timeout=_RELOAD_TIMEOUT)
        if code:
            raise RuntimeError(f"systemctl daemon-reload exited with code {code}: {error}")

    def _write_unit(self, job, profile):
        try:
            changed = serving.write_unit(profile, self._runtime)
        except serving.ProfileError as error:
            raise RuntimeError(str(error)) from error
        if changed:
            self._output(job, f"Updated {serving.unit_name(profile)}\n".encode())
            self._reload()

    def _prepare(self, job, target):
        """Check the profile's files and write its unit before anything running is stopped."""
        profile = self._profile(target)
        if profile["disabled_reason"]:
            raise RuntimeError(f"{target} is disabled: {profile['disabled_reason']}")
        try:
            serving.validate_profile(profile, self._runtime)
        except serving.ProfileError as error:
            raise RuntimeError(str(error)) from error
        self._write_unit(job, profile)

    def _stop(self, job, name):
        """Stop the unit, then remove the container, which lives outside its cgroup: an older unit,
        a stop that timed out or a unit that is already stopped leaves it running."""
        profile = self._profile(name)
        container = serving.container_name(profile)
        try:
            self._unit_action(job, "stop", name)
        finally:  # a failed or timed-out stop is exactly when the container survives
            code, _, error = _query(serving.remove_command(profile, self._runtime), timeout=_PODMAN_TIMEOUT)
            if code:
                raise RuntimeError(f"podman rm {container} exited with code {code}: {error}")
            code, _, error = _query(serving.exists_command(profile, self._runtime), timeout=_PODMAN_TIMEOUT)
            if code == 0:
                raise RuntimeError(f"container {container} still exists after stopping {name}")
            if code != 1:
                raise RuntimeError(f"podman container exists {container} exited with code {code}: {error}")

    def _serve(self, job):
        target = job.target
        if job.action == "stop":  # any state: a crash-looping or still-loading profile must stop too
            self._stop(job, target)
            state = self._profile_states()[target]
            if state not in ("inactive", "failed"):
                raise RuntimeError(f"{target} is {state} after stop; expected inactive")
            return
        states = self._profile_states()
        conflicts = self._conflicts(target)
        for profile in (target, *conflicts):
            if states[profile] not in _STEADY_STATES:
                raise RuntimeError(f"{profile} is {states[profile]}; cannot {job.action} {target}")
        self._prepare(job, target)
        others = [name for name in conflicts if states[name] == "active"]
        for name in others:
            self._stop(job, name)
        if others:
            for name, state in self._profile_states().items():
                if (name in conflicts and state not in ("inactive", "failed")) or (
                        name == target and state not in _STEADY_STATES):
                    raise RuntimeError(f"{name} is {state}; cannot {job.action} {target}")
        if job.action == "restart" and states[target] == "active":
            self._stop(job, target)
        if states[target] == "failed":  # a unit that hit its start limit refuses to start until reset
            self._unit_action(job, "reset-failed", target)
        self._unit_action(job, "start", target)
        states = self._profile_states()
        if states[target] != "active":
            raise RuntimeError(f"{target} is {states[target]} after {job.action}; expected active")
        for name in conflicts:
            if states[name] not in ("inactive", "failed"):
                raise RuntimeError(f"{name} is {states[name]} after starting {target}")

    def save_profile(self, raw):
        """Validate and store a profile, then write its unit. Takes effect at the next start."""
        try:
            profile = serving.validate_profile(raw, self._runtime)
        except serving.ProfileError as error:
            raise ManagementError(400, str(error)) from error
        name = profile["id"]
        state = self._profile_states().get(name) if name in self._profiles else None
        if state is not None and state not in _STEADY_STATES:
            raise ManagementError(409, f"{name} is {state}; wait for it to settle")
        with self._lock:
            self._check_idle()
            try:
                serving.write_unit(profile, self._runtime)
            except (serving.ProfileError, OSError) as error:
                raise ManagementError(400, str(error)) from error
            profiles = {**self._profiles, name: profile}
            try:
                serving.save_profiles(self._profiles_path, profiles)
            except OSError as error:
                raise ManagementError(500, f"cannot save profiles: {error}") from error
            self._profiles = profiles
        try:
            self._reload()
        except (OSError, RuntimeError) as error:
            raise ManagementError(500, f"profile saved but {error}") from error
        return {"profile": profile, "restart_required": state == "active"}

    def delete_profile(self, name):
        if name not in self._profiles:
            raise ManagementError(404, "unknown serving profile")
        state = self._profile_states()[name]
        if state not in ("inactive", "failed"):
            raise ManagementError(409, f"{name} is {state}; stop it first")
        with self._lock:
            self._check_idle()
            profiles = {key: value for key, value in self._profiles.items() if key != name}
            try:
                serving.save_profiles(self._profiles_path, profiles)
                serving.remove_unit(self._profiles[name], self._runtime)
            except OSError as error:
                raise ManagementError(500, f"cannot delete profile: {error}") from error
            self._profiles = profiles
        try:
            self._reload()
        except (OSError, RuntimeError) as error:
            raise ManagementError(500, f"profile deleted but {error}") from error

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
