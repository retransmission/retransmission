"""Check the swarm rig's syscall shim, swarm_shim.c, without Docker.

Usage (from the repository root)
-------------------------------
    python3 -m unittest discover -s tools/profiling -v
    PYTHONPATH=tools/profiling python3 -m unittest test_shim -v

Compiles the shim with the system's C compiler and runs a probe under
LD_PRELOAD: a cachestat(2) call through glibc's syscall(), as the daemon
makes it, and closes of a file open for writing and of one open for reading.
"""

import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

SHIM = Path(__file__).with_name("swarm_shim.c")
COUNTERS = struct.Struct("=3Q")
PROBE = r"""
import ctypes, json, os, sys

libc = ctypes.CDLL(None, use_errno=True)


class Range(ctypes.Structure):
    _fields_ = [("off", ctypes.c_uint64), ("len", ctypes.c_uint64)]


class Stat(ctypes.Structure):
    _fields_ = [(name, ctypes.c_uint64) for name in ("nr_cache", "nr_dirty", "nr_writeback", "nr_evicted",
                                                     "nr_recently_evicted")]


path = sys.argv[1]
written = os.open(path, os.O_RDWR | os.O_CREAT, 0o644)
os.write(written, b"x" * 8192)
status = Stat()
result = libc.syscall(451, written, ctypes.byref(Range(0, 8192)), ctypes.byref(status), 0)
error = ctypes.get_errno() if result else 0
os.close(written)
os.close(os.open(path, os.O_RDONLY))
print(json.dumps({"result": result, "errno": error, "cached_pages": status.nr_cache}))
"""


@unittest.skipUnless(sys.platform == "linux" and shutil.which("cc"), "Linux and a C compiler")
class ShimTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.root = Path(cls.temp.name)
        cls.library = cls.root / "swarm-shim.so"
        subprocess.run(["cc", "-O2", "-Wall", "-Wextra", "-Werror", "-shared", "-fPIC", "-o", str(cls.library),
                        str(SHIM), "-ldl"], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def probe(self, **env):
        # stdout is a pipe, so the probe's own exit closes no regular file.
        result = subprocess.run([sys.executable, "-I", "-c", PROBE, str(self.root / "file")], capture_output=True,
                                text=True, check=True, env={"PATH": os.environ["PATH"], **env})
        return json.loads(result.stdout)

    def counters(self, path):
        return dict(zip(("cachestat_refused", "syncs", "sync_nanoseconds"), COUNTERS.unpack(path.read_bytes())))

    def test_without_settings_the_shim_changes_nothing(self):
        counters = self.root / "idle.counters"
        unshimmed = self.probe()
        self.assertEqual(self.probe(LD_PRELOAD=str(self.library), SWARM_SHIM_COUNTERS=str(counters)), unshimmed)
        self.assertEqual(self.counters(counters), {"cachestat_refused": 0, "syncs": 0, "sync_nanoseconds": 0})

    def test_inline_reads_off_refuses_cachestat(self):
        counters = self.root / "inline.counters"
        result = self.probe(LD_PRELOAD=str(self.library), SWARM_SHIM_INLINE_READS="off",
                            SWARM_SHIM_COUNTERS=str(counters))
        self.assertEqual((result["result"], result["errno"]), (-1, 38))
        self.assertEqual(self.counters(counters)["cachestat_refused"], 1)
        self.assertEqual(self.counters(counters)["syncs"], 0)

    def test_sync_on_close_syncs_files_open_for_writing(self):
        counters = self.root / "sync.counters"
        self.probe(LD_PRELOAD=str(self.library), SWARM_SHIM_SYNC_ON_CLOSE="1", SWARM_SHIM_COUNTERS=str(counters))
        counted = self.counters(counters)
        # The written file's close, not the read-only one's.
        self.assertEqual(counted["syncs"], 1)
        self.assertGreater(counted["sync_nanoseconds"], 0)
        self.assertEqual(counted["cachestat_refused"], 0)

    def test_counters_that_cannot_be_written_stop_the_process(self):
        result = subprocess.run([sys.executable, "-I", "-c", "pass"], capture_output=True, text=True,
                                env={"LD_PRELOAD": str(self.library),
                                     "SWARM_SHIM_COUNTERS": str(self.root / "missing" / "counters")})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("SWARM_SHIM_COUNTERS", result.stderr)


if __name__ == "__main__":
    unittest.main()
