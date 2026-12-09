#!/usr/bin/env python3
"""CPU-only tests for the monitor's local management worker."""

import importlib.util
import json
from pathlib import Path
import sys
import tempfile
import time
import unittest
from unittest import mock


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("management", ROOT / "tools/monitor/management.py")
management = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(management)

GUFO = '''
import json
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
else:
    assert len(args) == 2 and args[0] == "--" and operation in ("start", "stop"), args
    unit = args[1]
    state["actions"].append([operation, unit])
    failed = operation == "start" and state["fail_start"]
    state["units"][unit] = "failed" if failed else "active" if operation == "start" else "inactive"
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
        self.config = {
            "gufo_command": [sys.executable, str(gufo)],
            "profiles": [{"id": "old", "label": "Old", "unit": "old.service"},
                         {"id": "new", "label": "New", "unit": "new.service"}],
        }
        patch = mock.patch.object(
            management, "_SYSTEMCTL",
            (sys.executable, str(systemctl), str(self.systemd_state), *management._SYSTEMCTL[1:]),
        )
        patch.start()
        self.addCleanup(patch.stop)

    def manager(self, *, fail_start=False, **unit_states):
        self.config_path.write_text(json.dumps(self.config))
        states = {"old.service": "active", "new.service": "inactive", "unmanaged.service": "active"}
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
        profile = self.config["profiles"][0]
        for config in (
                {**self.config, "gufo_command": ["gufo"]},
                {**self.config, "profiles": [profile, {**profile, "unit": "other.service"}]},
                {**self.config, "profiles": [profile, {**profile, "id": "other"}]},
                {**self.config, "profiles": [{**profile, "unit": "old*.service"}]},
                {**self.config, "profiles": [{**profile, "unit": "old.socket"}]},
                {**self.config, "profiles": [{**profile, "command": ["ls"]}]},
                {**self.config, "extra": None},
        ):
            with self.subTest(config=config):
                self.config_path.write_text(json.dumps(config))
                with self.assertRaises(management.ManagementError) as error:
                    management.Management(self.config_path)
                self.assertEqual(error.exception.status, 400)
        self.config_path.write_text('{"gufo_command":["/usr/bin/gufo"],"profiles":[],"profiles":[]}')
        with self.assertRaisesRegex(management.ManagementError, "duplicate JSON field"):
            management.Management(self.config_path)

    def test_switch_only_disrupts_configured_profiles(self):
        manager = self.manager()
        status, job = self.finished(manager, manager.submit("start", "new"))
        self.assertEqual(job["state"], "succeeded", job["output"])
        self.assertEqual(status["profiles"], [{"id": "old", "label": "Old", "state": "inactive"},
                                              {"id": "new", "label": "New", "state": "active"}])
        systemd = json.loads(self.systemd_state.read_text())
        self.assertEqual(systemd["actions"], [["stop", "old.service"], ["start", "new.service"]])
        self.assertEqual(systemd["units"]["unmanaged.service"], "active")
        with self.assertRaises(management.ManagementError) as error:
            manager.submit("stop", "unmanaged.service")
        self.assertEqual(error.exception.status, 404)

    def test_failed_switch_is_not_ready(self):
        manager = self.manager(fail_start=True)
        status, job = self.finished(manager, manager.submit("start", "new"))
        self.assertEqual(job["state"], "failed")
        self.assertIn("fixture start rejected", job["output"])
        self.assertEqual([profile["state"] for profile in status["profiles"]], ["inactive", "failed"])
        self.assertEqual(json.loads(self.systemd_state.read_text())["actions"],
                         [["stop", "old.service"], ["start", "new.service"]])

    def test_switch_leaves_transitional_service_alone(self):
        manager = self.manager(**{"old.service": "activating"})
        status, job = self.finished(manager, manager.submit("start", "new"))
        self.assertEqual(job["state"], "failed")
        self.assertEqual([profile["state"] for profile in status["profiles"]], ["activating", "inactive"])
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


if __name__ == "__main__":
    unittest.main()
