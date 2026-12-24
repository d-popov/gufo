#!/usr/bin/env python3
"""glimmer_compare_dumps.py refuses dumps it cannot compare. Exits 77 without numpy."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

try:
    import numpy as np
except ImportError:
    print("SKIP: numpy is not installed")
    sys.exit(77)

TOOL = Path(__file__).with_name("glimmer_compare_dumps.py")
TOP = 64
VOCAB = 200


class CompareDumpsTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.path = Path(directory.name)
        rng = np.random.default_rng(1)
        self.base = rng.normal(size=(6, VOCAB)).astype("<f4")
        self.near = (self.base + rng.normal(scale=0.2, size=self.base.shape)).astype("<f4")
        self.far = (self.base + rng.normal(scale=0.2, size=self.base.shape)).astype("<f4")

    @staticmethod
    def top(logits):
        return np.argsort(-logits, axis=1, kind="stable")[:, :TOP].astype("<i4")

    def dump(self, name, logits, ref=None):
        """A GLOR dump of `logits`, gathered at the top ids of the logits `ref`."""
        ids = self.top(logits)
        at = ids if ref is None else self.top(ref)[: len(logits)]
        out = b"GLOR" + struct.pack("<IIII", 1, len(logits), TOP, ref is not None)
        for row, own, gathered in zip(logits, ids, at):
            lse = np.log(np.exp(row.astype(np.float64)).sum())
            out += struct.pack("<f", lse) + own.tobytes() + row[own].tobytes() + row[gathered].tobytes()
        path = self.path / name
        path.write_bytes(out)
        return path

    def tensors(self, name, rows):
        path = self.path / name
        path.write_bytes(b"GLTN" + struct.pack("<II", 1, 1) + b"x" + struct.pack("<III", 0, rows, 2)
                         + np.ones(rows * 2, "<f4").tobytes())
        return path

    def compare(self, mode, ref, our):
        return subprocess.run([sys.executable, TOOL, mode, ref, our], capture_output=True, text=True, check=False)

    def assert_refused(self, result, message):
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertEqual(result.stdout, "")
        self.assertIn(message, result.stderr)

    def test_accepts_itself_and_a_dump_made_against_the_reference(self):
        ref = self.dump("ref", self.base)
        same = self.compare("logits", ref, ref)
        self.assertEqual(same.returncode, 0, same.stderr)
        self.assertIn("meanKL=0.000e+00", same.stdout)
        near = self.compare("logits", ref, self.dump("near", self.near, self.base))
        self.assertEqual(near.returncode, 0, near.stderr)
        self.assertNotIn("meanKL=0.000e+00", near.stdout)

    def test_refuses_logits_gathered_for_another_reference(self):
        # Two runs dumped against `base` do not hold logits at each other's ids.
        near, far = self.dump("near", self.near, self.base), self.dump("far", self.far, self.base)
        self.assert_refused(self.compare("logits", near, far), "not dumped with --ref")

    def test_refuses_a_dump_made_without_the_reference(self):
        self.assert_refused(self.compare("logits", self.dump("ref", self.base), self.dump("near", self.near)),
                            "top-64 ids differ")

    def test_refuses_different_lengths(self):
        ref, short = self.dump("ref", self.base), self.dump("short", self.near[:4], self.base)
        self.assert_refused(self.compare("logits", ref, short), "positions")
        self.assert_refused(self.compare("logits", short, ref), "positions")
        self.assert_refused(self.compare("tensors", self.tensors("a", 5), self.tensors("b", 3)), "x is (3, 2)")


if __name__ == "__main__":
    unittest.main()
