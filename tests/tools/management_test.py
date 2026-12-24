#!/usr/bin/env python3
"""CPU-only tests for the monitor's local management worker."""

import importlib.util
import json
import os
import signal
from pathlib import Path
import sys
import tempfile
import time
import unittest
from unittest import mock


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/monitor"))
import serving  # noqa: E402
SPEC = importlib.util.spec_from_file_location("management", ROOT / "tools/monitor/management.py")
management = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(management)

GUFO = '''
import json
import os
import signal
import signal
import sys
import time

args = sys.argv[1:]
if args == ["model", "list", "--json"]:
    print(json.dumps({"store": "/local", "problems": [], "sources": [], "models": [
        {"id": "curated", "description": "Pinned", "status": "available", "downloadable": True,
         "defaultBytes": 20, "extensionStatus": "built-in"},
        {"id": "owner/repo", "description": "", "status": "installed", "downloadable": False,
         "extensionStatus": "not installed", "path": "/local/model"},
    ]}))
elif args == ["model", "install", "curated"]:
    def interrupted(signum, frame):
        print("caught SIGTERM", flush=True)

    signal.signal(signal.SIGTERM, interrupted)
    print("omitted head" + "x" * (20 << 10))
    print("waiting to be cancelled", flush=True)
    time.sleep(5)
    sys.exit(4)
else:
    sys.exit(f"unexpected arguments: {args!r}")
'''

SYSTEMCTL = '''
import json
import os
import signal
from pathlib import Path
import sys

path = Path(sys.argv[1])
flags = sys.argv[2:5]
operation, *args = sys.argv[5:]
assert flags == ["--user", "--no-pager", "--no-ask-password"], flags
state = json.loads(path.read_text())
if operation == "show":
    assert args[:2] == ["--property=Id,LoadState,ActiveState", "--"], args
    for unit in args[2:]:
        print(f"Id={unit}")
        print(f"LoadState={'loaded' if unit in state['units'] else 'not-found'}")
        print(f"ActiveState={state['units'].get(unit, 'inactive')}\\n")
elif operation == "daemon-reload":
    assert args == [], args
    state["reloads"] = state.get("reloads", 0) + 1
    next_path = path.with_suffix(".next")
    next_path.write_text(json.dumps(state))
    next_path.replace(path)
else:
    assert len(args) == 2 and args[0] == "--" and operation in ("start", "stop", "reset-failed"), args
    unit = args[1]
    state["actions"].append([operation, unit])
    failed = operation == "start" and state["fail_start"]
    state["units"][unit] = (
        "failed" if failed else "active" if operation == "start" else "inactive")
    next_path = path.with_suffix(".next")
    next_path.write_text(json.dumps(state))
    next_path.replace(path)
    if failed:
        print("fixture start rejected", file=sys.stderr)
        sys.exit(1)
'''


class ManagementTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        path = Path(directory.name)
        gufo, systemctl = path / "gufo.py", path / "systemctl.py"
        gufo.write_text(GUFO)
        systemctl.write_text(SYSTEMCTL)
        self.config_path = path / "management.json"
        self.systemd_state = path / "systemd.json"
        self.models = path / "models"
        self.models.mkdir()
        for name in ("old.gguf", "new.gguf", "fresh.gguf", "draft.gguf"):
            (self.models / name).write_bytes(b"GGUF")
        (self.models / "asr").mkdir()
        (self.models / "asr" / "config.json").write_text("{}")
        for name in ("repo", "rocm", "keys"):
            (path / name).mkdir()
        self.units = path / "units"
        self.logs = path / "logs"
        self.runtime = {
            "podman": "/usr/bin/podman", "storage_root": str(path / "storage"), "tmp_dir": str(path / "tmp"),
            "runroot": str(path / "run"), "image": "localhost/gufo-build", "repo": str(path / "repo"),
            "rocm": str(path / "rocm"), "keys_dir": str(path / "keys"), "model_roots": [str(self.models)],
            "log_dir": str(self.logs), "unit_dir": str(self.units),
            "binaries": {"local": str(path / "repo/gufo")},
            "llama_binaries": {"llama": str(path / "llama/llama-server")},
        }
        self.config = {"gufo_command": [sys.executable, str(gufo)], "runtime": self.runtime}
        self.profiles_path = path / "profiles.json"
        self.llm = lambda name, port=1234, **extra: {
            "id": name, "label": name.title(), "kind": "llm", "binary": "local", "model": str(self.models / f"{name}.gguf"),
            "mmproj": None, "speculative": "none", "draft_model": None, "port": port, "session_classes": [],
            "sessions": None, "context": None, "cache_ram_bytes": None, "max_pending": None,
            "max_pending_per_client": None, "peek_sessions": None, "extra_args": [], **extra}
        self.voice = {"id": "voice", "label": "Voice", "kind": "speech", "binary": "local",
                      "services": [{"mode": "asr", "port": 1235, "model": str(self.models / "asr")}]}
        self.profiles = [self.llm("old"), self.llm("new"), self.voice]
        patch = mock.patch.object(
            management, "_SYSTEMCTL",
            (sys.executable, str(systemctl), str(self.systemd_state), *management._SYSTEMCTL[1:]),
        )
        patch.start()
        self.addCleanup(patch.stop)

    def manager(self, *, fail_start=False, **unit_states):
        self.config_path.write_text(json.dumps(self.config))
        self.profiles_path.write_text(json.dumps({"profiles": self.profiles}))
        states = {"gufo-old.service": "active", "gufo-new.service": "inactive",
                  "gufo-voice.service": "active", "unmanaged.service": "active"}
        states.update(unit_states)
        self.systemd_state.write_text(json.dumps({"units": states, "actions": [], "fail_start": fail_start}))
        return management.Management(self.config_path)

    def wait_for_job(self, manager, job_id, condition):
        deadline = time.monotonic() + 4
        while time.monotonic() < deadline:
            status = manager.status()
            job = next(item for item in status["jobs"] if item["id"] == job_id)
            if condition(job):
                return status, job
            time.sleep(0.01)
        self.fail(f"job did not reach expected state: {job}")

    def finished(self, manager, job_id):
        return self.wait_for_job(manager, job_id, lambda job: job["state"] not in ("queued", "running"))

    def test_strict_configuration(self):
        for config in (
                {**self.config, "gufo_command": ["gufo"]},
                {**self.config, "profiles": []},
                {**self.config, "runtime": {**self.runtime, "extra": 1}},
                {**self.config, "runtime": {**self.runtime, "binaries": {}}},
                {**self.config, "runtime": {**self.runtime, "model_roots": ["relative"]}},
                {**self.config, "runtime": {**self.runtime, "image": "--privileged"}},
        ):
            with self.subTest(config=config):
                self.config_path.write_text(json.dumps(config))
                with self.assertRaises(management.ManagementError) as error:
                    management.Management(self.config_path)
                self.assertEqual(error.exception.status, 400)
        self.config_path.write_text('{"gufo_command":["/usr/bin/gufo"],"runtime":{},"runtime":{}}')
        with self.assertRaisesRegex(management.ManagementError, "duplicate JSON field"):
            management.Management(self.config_path)

    def test_switch_only_disrupts_configured_profiles(self):
        manager = self.manager()
        status, job = self.finished(manager, manager.submit("start", "new"))
        self.assertEqual(job["state"], "succeeded", job["output"])
        self.assertEqual([(row["id"], row["state"]) for row in status["profiles"]],
                         [("old", "inactive"), ("new", "active"), ("voice", "active")])
        systemd = json.loads(self.systemd_state.read_text())
        self.assertEqual(systemd["actions"], [["stop", "gufo-old.service"], ["start", "gufo-new.service"]])
        self.assertEqual(systemd["units"]["unmanaged.service"], "active")
        self.assertEqual(systemd["units"]["gufo-voice.service"], "active")  # other ports: left running
        self.assertTrue((self.units / "gufo-new.service").read_text().startswith(serving.MARKER))
        with self.assertRaises(management.ManagementError) as error:
            manager.submit("stop", "unmanaged.service")
        self.assertEqual(error.exception.status, 404)

    def test_restart_stops_then_starts_the_running_profile(self):
        manager = self.manager()
        status, job = self.finished(manager, manager.submit("restart", "old"))
        self.assertEqual(job["state"], "succeeded", job["output"])
        self.assertEqual([row["state"] for row in status["profiles"]], ["active", "inactive", "active"])
        self.assertEqual(json.loads(self.systemd_state.read_text())["actions"],
                         [["stop", "gufo-old.service"], ["start", "gufo-old.service"]])

    def test_start_resets_a_unit_that_hit_its_start_limit(self):
        manager = self.manager(**{"gufo-old.service": "failed"})
        _, job = self.finished(manager, manager.submit("restart", "old"))
        self.assertEqual(job["state"], "succeeded", job["output"])
        self.assertEqual(json.loads(self.systemd_state.read_text())["actions"],
                         [["reset-failed", "gufo-old.service"], ["start", "gufo-old.service"]])

    def test_failed_switch_is_not_ready(self):
        manager = self.manager(fail_start=True)
        status, job = self.finished(manager, manager.submit("start", "new"))
        self.assertEqual(job["state"], "failed")
        self.assertIn("fixture start rejected", job["output"])
        self.assertEqual([profile["state"] for profile in status["profiles"]], ["inactive", "failed", "active"])
        self.assertEqual(json.loads(self.systemd_state.read_text())["actions"],
                         [["stop", "gufo-old.service"], ["start", "gufo-new.service"]])

    def test_switch_leaves_transitional_service_alone(self):
        manager = self.manager(**{"gufo-old.service": "activating"})
        status, job = self.finished(manager, manager.submit("start", "new"))
        self.assertEqual(job["state"], "failed")
        self.assertEqual([profile["state"] for profile in status["profiles"]], ["activating", "inactive", "active"])
        self.assertEqual(json.loads(self.systemd_state.read_text())["actions"], [])

    def test_catalog_allowlist_cancel_and_bounded_output(self):
        manager = self.manager()
        models = manager.status()["models"]
        self.assertEqual([(row["id"], row["downloadable"], row["defaultBytes"]) for row in models],
                         [("curated", True, 20), ("owner/repo", False, 0)])
        for target in ("owner/repo", "unknown", "--component"):
            with self.subTest(target=target), self.assertRaises(management.ManagementError) as error:
                manager.submit("install", target)
            self.assertEqual(error.exception.status, 404)
        job_id = manager.submit("install", "curated")
        self.wait_for_job(manager, job_id, lambda job: "waiting to be cancelled" in job["output"])
        with self.assertRaises(management.ManagementError) as error:
            manager.submit("start", "new")
        self.assertEqual(error.exception.status, 409)
        self.assertEqual(manager.submit("cancel", job_id), job_id)
        _, job = self.finished(manager, job_id)
        self.assertEqual(job["state"], "cancelled", job["output"])
        self.assertIn("caught SIGTERM", job["output"])
        self.assertNotIn("omitted head", job["output"])
        self.assertLessEqual(len(job["output"]), 8 << 10)
        _, stop = self.finished(manager, manager.submit("stop", "old"))
        self.assertEqual(stop["state"], "succeeded", stop["output"])

    def test_save_writes_unit_and_profile_and_applies_on_restart(self):
        manager = self.manager()
        edited = self.llm("old", session_classes=[{"name": "m", "count": 2, "context": 4096}],
                          speculative="mtp", draft_model=str(self.models / "draft.gguf"),
                          cache_ram_bytes="off", peek_sessions=32, extra_args=["--think", "off"])
        result = manager.save_profile(edited)
        self.assertTrue(result["restart_required"])  # the old profile is running
        stored = json.loads(self.profiles_path.read_text())["profiles"]
        self.assertEqual([row["id"] for row in stored], ["old", "new", "voice"])
        self.assertEqual(stored[0]["session_classes"], [{"name": "m", "count": 2, "context": 4096}])
        unit = (self.units / "gufo-old.service").read_text()
        for expected in ('"--session-class" "m=2x4096"', '"--mtp-model" "%s"' % (self.models / "draft.gguf"),
                         '"--cache-ram-bytes" "off"', '"--peek-sessions" "32"', '"--think" "off"',
                         '"-p" "127.0.0.1:1234:1234"', f"StandardOutput=append:{self.logs}/gufo-llm.log"):
            self.assertIn(expected, unit)
        self.assertEqual(json.loads(self.systemd_state.read_text())["reloads"], 1)
        state = manager.status()
        self.assertIn("--session-class m=2x4096", state["profiles"][0]["command"])
        self.assertEqual(state["binaries"], ["local"])

    def test_save_rejects_unsafe_profiles(self):
        manager = self.manager()
        outside = Path(self.config_path.parent) / "outside.gguf"
        outside.write_bytes(b"GGUF")
        link = self.models / "escape.gguf"
        link.symlink_to(outside)
        for name, change in {
                "model outside the roots": {"model": str(outside)},
                "symlink out of the roots": {"model": str(link)},
                "relative model": {"model": "old.gguf"},
                "missing model": {"model": str(self.models / "nope.gguf")},
                "unknown binary": {"binary": "/bin/sh"},
                "unknown field": {"image": "evil"},
                "bad id": {"id": "../x"},
                "flag injection": {"extra_args": ["--think=off; rm"]},
                "managed flag": {"extra_args": ["--api-key-file=/etc/passwd"]},
                "trace file": {"extra_args": ["--trace", "/tmp/x"]},
                "shell word": {"extra_args": ["$(id)"]},
                "classes with sessions": {"session_classes": [{"name": "a", "count": 1, "context": 4096}], "sessions": 2},
                "draft without mode": {"draft_model": str(self.models / "draft.gguf")},
                "dflash2 without draft": {"speculative": "dflash2"},
                "per client above pending": {"max_pending": 2, "max_pending_per_client": 3},
                "privileged port": {"port": 80}}.items():
            with self.subTest(name), self.assertRaises(management.ManagementError) as error:
                manager.save_profile({**self.llm("fresh"), **change})
            self.assertEqual(error.exception.status, 400)
        self.assertFalse((self.units / "gufo-fresh.service").exists())
        self.assertEqual([row["id"] for row in json.loads(self.profiles_path.read_text())["profiles"]],
                         ["old", "new", "voice"])

    def test_save_never_overwrites_a_unit_it_did_not_write(self):
        manager = self.manager()
        self.units.mkdir()
        (self.units / "gufo-fresh.service").write_text("[Service]\nExecStart=/bin/true\n")
        with self.assertRaisesRegex(management.ManagementError, "not generated"):
            manager.save_profile(self.llm("fresh"))
        self.assertEqual((self.units / "gufo-fresh.service").read_text(), "[Service]\nExecStart=/bin/true\n")

    def test_speech_profile_runs_every_server_and_delete_removes_unit(self):
        manager = self.manager()
        voice = {**self.voice, "id": "talk", "services": [
            {"mode": "asr", "port": 1245, "model": str(self.models / "asr")},
            {"mode": "tts", "port": 1246, "model": str(self.models / "asr")}]}
        manager.save_profile(voice)
        unit = (self.units / "gufo-talk.service").read_text()
        self.assertIn('"127.0.0.1:1245:1245"', unit)
        self.assertIn('"127.0.0.1:1246:1246"', unit)
        self.assertIn(f'"asr" "1245" "{self.models}/asr" "tts" "1246"', unit)
        self.assertIn("$$1", unit)  # script variables survive systemd's expansion
        self.assertIn(f"append:{self.logs}/gufo-speech.log", unit)
        with self.assertRaises(management.ManagementError) as error:
            manager.delete_profile("voice")  # running
        self.assertEqual(error.exception.status, 409)
        manager.delete_profile("talk")
        self.assertFalse((self.units / "gufo-talk.service").exists())
        self.assertNotIn("talk", [row["id"] for row in manager.status()["profiles"]])

    def test_start_refuses_a_profile_whose_files_vanished_before_stopping_anything(self):
        manager = self.manager()
        (self.models / "new.gguf").unlink()
        _, job = self.finished(manager, manager.submit("start", "new"))
        self.assertEqual(job["state"], "failed")
        self.assertIn("not a file", job["output"])
        self.assertEqual(json.loads(self.systemd_state.read_text())["actions"], [])

    def test_scan_lists_first_shards_and_model_directories(self):
        (self.models / "big-00001-of-00002.gguf").write_bytes(b"x")
        (self.models / "big-00002-of-00002.gguf").write_bytes(b"x")
        files, directories = serving.scan_models(serving.parse_runtime(self.runtime))
        names = sorted(Path(row["path"]).name for row in files)
        self.assertEqual(names, ["big-00001-of-00002.gguf", "draft.gguf", "fresh.gguf", "new.gguf", "old.gguf"])
        self.assertEqual(directories, [str(self.models / "asr")])

    def test_companion_model_shares_the_container_and_starts_after_the_primary_listens(self):
        manager = self.manager()
        companion = {"binary": "local", **{k: v for k, v in self.llm("fresh", 1238).items()
                                           if k not in ("id", "label", "kind", "binary")},
                     "speculative": "dflash2", "draft_model": str(self.models / "draft.gguf")}
        result = manager.save_profile({**self.llm("old"), "id": "pair", "label": "Pair", "companion": companion})
        self.assertEqual(serving.ports(result["profile"]), [1234, 1238])
        unit = (self.units / "gufo-pair.service").read_text()
        self.assertIn('"127.0.0.1:1238:1238"', unit)
        self.assertIn("exec %s serve --host 0.0.0.0 --port 1238" % (self.runtime["binaries"]["local"]),
                      unit.replace('"', ""))
        self.assertIn("--dflash-model", unit)
        for change in ({"port": 1234}, {"binary": "nope"}, {"id": "x"}):
            with self.subTest(change), self.assertRaises(management.ManagementError):
                manager.save_profile({**self.llm("old"), "id": "pair2", "label": "P", "companion": {**companion, **change}})
        # Both models' ports count: a profile on the companion's port conflicts with the pair.
        manager.save_profile(self.llm("new", 1238))
        self.assertEqual(sorted(manager._conflicts("pair")), ["new", "old"])

    def test_llama_cpp_companion_serves_a_model_gufo_cannot_load_beside_the_primary(self):
        manager = self.manager()
        self.assertEqual(manager.status()["llama_binaries"], ["llama"])
        companion = {"binary": "llama", **{k: v for k, v in self.llm("fresh", 1238).items()
                                           if k not in ("id", "label", "kind", "binary")},
                     "session_classes": [{"name": "glimmer-1.5", "count": 2, "context": 81920}],
                     "max_pending": 16, "extra_args": ["--temp", "1.0", "--top-k", "64"]}
        result = manager.save_profile({**self.llm("old"), "id": "pair", "label": "Pair", "companion": companion})
        self.assertIsNone(result["profile"]["companion"]["max_pending"])  # Gufo's scheduler fields do not apply
        unit = (self.units / "gufo-pair.service").read_text().replace('"', "")
        llama = self.runtime["llama_binaries"]["llama"]
        directory = os.path.dirname(llama)
        self.assertIn(f"-v {directory}:{directory}:ro", unit)
        # Two sessions share one pool of 2 x 80K, under the owner-only key file.
        self.assertIn(f"exec env LD_LIBRARY_PATH={directory}:", unit)
        self.assertIn(f"GPU_MAX_HW_QUEUES=1 {llama} -m {self.models / 'fresh.gguf'} --host 0.0.0.0 --port 1238 -c 163840 -np 2 "
                      "--kv-unified -ngl 999 -fa on --alias glimmer-1.5 --api-key-file "
                      f"{self.runtime['keys_dir']}/llama_api_keys --temp 1.0 --top-k 64", unit)
        self.assertIn(f"{self.runtime['binaries']['local']} serve --host 0.0.0.0 --port 1234", unit)  # the primary
        for change in ({"speculative": "dflash2", "draft_model": str(self.models / "draft.gguf")},
                       {"session_classes": [{"name": "a", "count": 1, "context": 4096},
                                            {"name": "b", "count": 1, "context": 4096}]},
                       {"session_classes": [], "sessions": 2, "context": 4096},
                       # Zero sessions would start llama-server with -np 0 -c 0, and its exit would end both models.
                       {"session_classes": [{"name": "glimmer-1.5", "count": 0, "context": 81920}]}):
            with self.subTest(change), self.assertRaises(management.ManagementError):
                manager.save_profile({**self.llm("old"), "id": "pair2", "label": "P", "companion": {**companion, **change}})

    def test_companion_script_waits_for_the_primary_and_ends_with_either(self):
        directory = Path(self.config_path.parent)
        primary, second = directory / "primary.sh", directory / "second.sh"
        primary.write_text(f"#!/bin/sh\nsleep 1\ndate +%s.%N > {directory}/listening\necho 'event=listening'\nsleep ${{1:-30}}\n")
        second.write_text(f"#!/bin/sh\ndate +%s.%N > {directory}/second\nsleep 30\n")
        for path in (primary, second):
            path.chmod(0o755)
        import subprocess
        started = time.time()
        process = subprocess.Popen(["sh", "-c", serving._COMPANION_SCRIPT, "sh", f"exec {second}", str(primary), "3"],
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
        try:
            deadline = time.time() + 6
            while time.time() < deadline and not (
                    (directory / "second").exists() and (directory / "second").read_text().strip()):
                time.sleep(0.05)
            listening = float((directory / "listening").read_text())
            began = float((directory / "second").read_text())
            self.assertGreaterEqual(began, listening)  # never before the primary listened
            self.assertGreater(listening - started, 0.9)
            self.assertEqual(process.wait(timeout=10), 1)  # the primary exits after 3 s: everything ends
        finally:
            try:
                os.killpg(process.pid, signal.SIGKILL)  # the supervisor's children would otherwise outlive the test
            except ProcessLookupError:
                pass

    def test_disabled_profile_cannot_start_and_nothing_running_is_stopped(self):
        manager = self.manager()
        manager.save_profile({**self.llm("new"), "disabled_reason": "does not fit in memory"})
        status = manager.status()
        self.assertEqual(next(row for row in status["profiles"] if row["id"] == "new")["disabled_reason"],
                         "does not fit in memory")
        _, job = self.finished(manager, manager.submit("start", "new"))
        self.assertEqual(job["state"], "failed")
        self.assertIn("disabled: does not fit in memory", job["output"])
        self.assertEqual(json.loads(self.systemd_state.read_text())["actions"], [])  # old keeps running

    def test_units_make_the_container_the_first_oom_victim_and_can_cap_memory(self):
        manager = self.manager()
        manager.save_profile({**self.llm("fresh"), "memory_max_gib": 90})
        unit = (self.units / "gufo-fresh.service").read_text()
        self.assertIn('"--oom-score-adj" "900"', unit)
        self.assertIn('"--memory" "90g" "--memory-swap" "90g"', unit)
        self.assertIn("Restart=on-failure", unit)  # a crash or GPU hang brings the server back
        self.assertIn("SuccessExitStatus=143", unit)  # but a stop from the page does not
        manager.save_profile(self.llm("fresh"))
        unit = (self.units / "gufo-fresh.service").read_text()
        self.assertIn('"--oom-score-adj" "900"', unit)
        self.assertNotIn('"--memory"', unit)
        with self.assertRaises(management.ManagementError):
            manager.save_profile({**self.llm("fresh"), "memory_max_gib": 0})


if __name__ == "__main__":
    unittest.main()
