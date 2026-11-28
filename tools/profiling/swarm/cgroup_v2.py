"""Read a cgroup v2 directory: the limits the kernel holds, and the counters that show them binding.

In a container with its own cgroup namespace, Docker's default on cgroup v2,
/sys/fs/cgroup is the container's own cgroup, read-only. A file the kernel
does not provide reads as missing, not as zero.
"""

from pathlib import Path

ROOT = Path("/sys/fs/cgroup")
MIB = 1024 * 1024
# The cpu.max period that Docker writes along with a CPU limit.
CPU_PERIOD_USEC = 100000
CPU_COUNTERS = ("usage_usec", "user_usec", "system_usec", "nr_periods", "nr_throttled", "throttled_usec")
IO_COUNTERS = ("rbytes", "wbytes", "rios", "wios")
# memory.stat lines worth keeping: what the cgroup's memory holds.
MEMORY_STAT = ("anon", "file", "file_dirty", "file_writeback", "shmem", "active_file", "inactive_file")


def read(root, name):
    try:
        return (root / name).read_text().strip()
    except FileNotFoundError:
        return None


def flat_keyed(text):
    """Lines of "key value", as in memory.events and cpu.stat."""
    return {key: int(value) for key, value in (line.split() for line in (text or "").splitlines())}


def nested_keyed(text):
    """Lines of "MAJ:MIN key=value ...", as in io.max and io.stat; "max" stays a string."""
    devices = {}
    for line in (text or "").splitlines():
        device, *pairs = line.split()
        devices[device] = {key: value if value == "max" else int(value)
                           for key, value in (pair.split("=", 1) for pair in pairs)}
    return devices


def limits(root=ROOT):
    return {"memory.max": read(root, "memory.max"), "memory.swap.max": read(root, "memory.swap.max"),
            "cpu.max": read(root, "cpu.max"), "io.max": nested_keyed(read(root, "io.max"))}


def limit_problems(held, memory_bytes=0, cpus=0, device=None, io=None):
    """Requested limits that the kernel does not hold. 0 or None requests no limit.

    io: io.max keys (rbps, riops, wbps, wiops) for the device.
    """
    problems = []
    if memory_bytes:
        if held["memory.max"] != str(memory_bytes):
            problems.append(f"memory.max is {held['memory.max']}, not {memory_bytes}")
        if held["memory.swap.max"] != "0":
            problems.append(f"memory.swap.max is {held['memory.swap.max']}, not 0")
    if cpus and held["cpu.max"] != (wanted := f"{round(cpus * CPU_PERIOD_USEC)} {CPU_PERIOD_USEC}"):
        problems.append(f"cpu.max is {held['cpu.max']}, not {wanted}")
    for key, value in (io or {}).items():
        if value and (actual := held["io.max"].get(device, {}).get(key)) != value:
            problems.append(f"io.max {key} for {device} is {actual}, not {value}")
    return problems


def counters(root=ROOT):
    peak = read(root, "memory.peak")
    return {"memory.peak": int(peak) if peak else None, "memory.events": flat_keyed(read(root, "memory.events")),
            "memory.stat": flat_keyed(read(root, "memory.stat")), "cpu.stat": flat_keyed(read(root, "cpu.stat")),
            "io.stat": nested_keyed(read(root, "io.stat"))}


def delta(before, after, seconds, device=None):
    """What the cgroup did between two counters() snapshots.

    memory.peak spans the cgroup's life, and memory.stat is the later snapshot's.
    io is for one device, or None without one.
    """
    def change(key, names):
        return {name: after[key].get(name, 0) - before[key].get(name, 0) for name in names}

    cpu = change("cpu.stat", CPU_COUNTERS)
    result = {"seconds": seconds, "cpu": cpu,
              "cpu_throttled_share": cpu["nr_throttled"] / cpu["nr_periods"] if cpu["nr_periods"] else None,
              "memory_events": change("memory.events", after["memory.events"]),
              "memory_peak_bytes": after["memory.peak"],
              "memory_stat": {name: after["memory.stat"][name] for name in MEMORY_STAT if name in after["memory.stat"]},
              "io": None}
    if device is not None:
        io = {name: after["io.stat"].get(device, {}).get(name, 0) - before["io.stat"].get(device, {}).get(name, 0)
              for name in IO_COUNTERS}
        result["io"] = {"device": device, **io,
                        "read_mib_per_second": io["rbytes"] / MIB / seconds,
                        "write_mib_per_second": io["wbytes"] / MIB / seconds,
                        "read_iops": io["rios"] / seconds, "write_iops": io["wios"] / seconds}
    return result
