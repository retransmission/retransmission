"""Check the swarm rig's syscall shim, swarm_shim.c, without Docker.

Usage (from the repository root)
-------------------------------
    python3 -m unittest discover -s tools/profiling/swarm -v
    PYTHONPATH=tools/profiling/swarm python3 -m unittest test_shim -v

Compiles the shim with the system's C compiler and runs probes under
LD_PRELOAD: a cachestat(2) call through glibc's syscall(), as the daemon
makes it; closes of a file open for writing and of one open for reading;
paced writes; and delayed reads and writes, one thread or several at once.
The probes get the environment and read the counts through
swarm_benchmark.Shim, as the daemon does.
"""

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

from swarm_benchmark import SHIM_COUNTERS, Shim

SHIM = Path(__file__).with_name("swarm_shim.c")
# Writes 4 MiB in 64 KiB pieces to argv[1], with pwrite() or os.write(), in
# argv[3] threads, then reads it back with pread() and preadv2(RWF_NOWAIT),
# and writes to a pipe; prints the seconds that writing and the plain reads
# took.
SHAPED = r"""
import json, os, sys, threading, time

path, call, threads = sys.argv[1], sys.argv[2], int(sys.argv[3])
piece = b"x" * 65536
fd = os.open(path, os.O_RDWR | os.O_CREAT, 0o644)


def write(first):
    for index in range(first, 64, threads):
        if call == "pwrite":
            os.pwrite(fd, piece, index * 65536)
        else:
            os.write(fd, piece)


def read(first):
    for index in range(first, 8, threads):
        os.pread(fd, 4096, index * 4096)


def timed(work):
    started = time.monotonic()
    workers = [threading.Thread(target=work, args=(first,)) for first in range(threads)]
    for worker in workers:
        worker.start()
    for worker in workers:
        worker.join()
    return time.monotonic() - started


written = timed(write)
read_seconds = timed(read)
try:
    os.preadv(fd, [bytearray(4096)], 0, os.RWF_NOWAIT)
except OSError:
    pass  # tmpfs refuses RWF_NOWAIT; the shim saw the call either way.
pipe_out, pipe_in = os.pipe()
os.write(pipe_in, b"y")
print(json.dumps({"write_seconds": written, "read_seconds": read_seconds}))
"""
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

    def shim(self, **settings):
        return Shim(self.library, Path(tempfile.mkdtemp(dir=self.root)), **settings)

    def shaped(self, directory, call="pwrite", threads=1, **settings):
        directory.mkdir(exist_ok=True)
        shim = self.shim(**settings)
        result = subprocess.run([sys.executable, "-I", "-c", SHAPED, str(directory / "file"), call, str(threads)],
                                capture_output=True, text=True, check=True,
                                env={"PATH": os.environ["PATH"], **shim.env})
        return json.loads(result.stdout), shim.read()

    def test_writes_are_paced_together_beneath_the_directory(self):
        data = self.root / "data"
        settings = {"write_pace_mib_per_second": 16, "data_directory": data}
        for call, threads in (("pwrite", 1), ("write", 1), ("pwrite", 4)):
            with self.subTest(call=call, threads=threads):
                timing, counted = self.shaped(data, call, threads, **settings)
                # 4 MiB at 16 MiB/s, whether one thread writes or four share the pace.
                self.assertGreater(timing["write_seconds"], 0.24)
                self.assertLess(timing["write_seconds"], 0.6)
                self.assertEqual((counted["paced_writes"], counted["paced_bytes"]), (64, 4 * 1024 * 1024))
                self.assertGreater(counted["pace_wait_seconds"], 0)
                self.assertEqual(counted["delayed_calls"], 0)
        # Elsewhere, and on the pipe, nothing waits.
        timing, counted = self.shaped(self.root / "elsewhere", **settings)
        self.assertLess(timing["write_seconds"], 0.1)
        self.assertEqual(counted["paced_writes"], 0)

    def test_each_blocking_read_and_write_waits_on_its_own(self):
        data = self.root / "delayed"
        settings = {"io_delay_ms": 20, "data_directory": data}
        timing, counted = self.shaped(data, **settings)
        # 64 writes and 8 reads of 20 ms; the RWF_NOWAIT read and the pipe write wait for nothing.
        self.assertGreater(timing["write_seconds"], 64 * 0.02)
        self.assertGreater(timing["read_seconds"], 8 * 0.02)
        self.assertEqual(counted["delayed_calls"], 72)
        # The time slept: at least the delays, and within the one thread's time.
        self.assertGreaterEqual(counted["delay_seconds"], 72 * 0.02)
        self.assertLess(counted["delay_seconds"], timing["write_seconds"] + timing["read_seconds"])
        self.assertEqual(counted["paced_writes"], 0)
        # Four threads overlap their delays.
        timing, counted = self.shaped(data, threads=4, **settings)
        self.assertLess(timing["write_seconds"], 64 * 0.02 / 2)
        self.assertEqual(counted["delayed_calls"], 72)

    def test_without_settings_the_shim_changes_nothing(self):
        counters = self.root / "idle.counters"
        unshimmed = self.probe()
        self.assertEqual(self.probe(LD_PRELOAD=str(self.library), SWARM_SHIM_COUNTERS=str(counters)), unshimmed)
        self.assertEqual(counters.read_bytes(), bytes(SHIM_COUNTERS.size))

    def test_inline_reads_off_refuses_cachestat(self):
        shim = self.shim(inline_reads="off")
        result = self.probe(**shim.env)
        self.assertEqual((result["result"], result["errno"]), (-1, 38))
        counted = shim.read()
        self.assertEqual((counted["cachestat_refused"], counted["syncs"]), (1, 0))

    def test_sync_on_close_syncs_files_open_for_writing(self):
        shim = self.shim(sync_on_close=True)
        self.probe(**shim.env)
        counted = shim.read()
        # The written file's close, not the read-only one's.
        self.assertEqual(counted["syncs"], 1)
        self.assertGreater(counted["sync_seconds"], 0)
        self.assertEqual(counted["cachestat_refused"], 0)

    def test_counters_that_cannot_be_written_stop_the_process(self):
        result = subprocess.run([sys.executable, "-I", "-c", "pass"], capture_output=True, text=True,
                                env={"LD_PRELOAD": str(self.library),
                                     "SWARM_SHIM_COUNTERS": str(self.root / "missing" / "counters")})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("SWARM_SHIM_COUNTERS", result.stderr)


if __name__ == "__main__":
    unittest.main()
