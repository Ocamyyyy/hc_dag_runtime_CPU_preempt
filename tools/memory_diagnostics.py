#!/usr/bin/env python3
import argparse
import json
import os
from pathlib import Path
import subprocess
import time
from collections import deque


def read(path):
    try:
        with open(path) as stream:
            return stream.read(65536)
    except OSError as error:
        return {"unavailable": str(error)}


def cgroup_files(pid):
    membership = read("/proc/{}/cgroup".format(pid))
    result = {"membership": membership}
    if not isinstance(membership, str):
        return result
    for line in membership.splitlines():
        hierarchy, controllers, relative = line.split(":", 2)
        if ".." in Path(relative).parts:
            continue
        if hierarchy == "0" and not controllers:
            root = Path("/sys/fs/cgroup") / relative.lstrip("/")
            names = ("memory.current", "memory.max", "memory.peak", "memory.events",
                     "memory.events.local", "memory.swap.current", "memory.pressure")
        elif "memory" in controllers.split(","):
            root = Path("/sys/fs/cgroup/memory") / relative.lstrip("/")
            names = ("memory.usage_in_bytes", "memory.limit_in_bytes", "memory.max_usage_in_bytes",
                     "memory.failcnt", "memory.oom_control", "memory.memsw.usage_in_bytes")
        else:
            continue
        for name in names:
            result[str(root / name)] = read(root / name)
    return result


def snapshot(pid):
    base = "/proc/{}".format(pid)
    row = {"schema": "board-memory-snapshot-v1", "monotonic_ns": time.monotonic_ns(),
           "pid": pid, "meminfo": read("/proc/meminfo"), "vmstat": read("/proc/vmstat"),
           "pressure": read("/proc/pressure/memory"), "status": read(base + "/status"),
           "smaps_rollup": read(base + "/smaps_rollup"), "cgroup": cgroup_files(pid)}
    try:
        row["thread_count"] = len(list(Path(base + "/task").iterdir()))
    except OSError as error:
        row["thread_count"] = {"unavailable": str(error)}
    return row


def summarize(path):
    tail = deque(maxlen=12)
    peak_rss = 0
    minimum_available = None
    malformed = 0
    count = 0
    def kilobytes(text, key):
        if isinstance(text, str):
            for line in text.splitlines():
                if line.startswith(key + ":"):
                    return int(line.split()[1])
        return None
    with open(path) as stream:
        for line in stream:
            try:
                row = json.loads(line)
            except json.JSONDecodeError:
                malformed += 1
                continue
            count += 1
            rss = kilobytes(row.get("process_status", row.get("status")), "VmRSS")
            available = kilobytes(row.get("meminfo"), "MemAvailable")
            if rss is not None:
                peak_rss = max(peak_rss, rss)
            if available is not None:
                minimum_available = available if minimum_available is None else min(minimum_available, available)
            tail.append({"stage": row.get("stage", "EXTERNAL_SNAPSHOT"), "detail": row.get("detail", ""),
                         "monotonic_us": row.get("monotonic_us"), "rss_kib": rss,
                         "available_kib": available, "last_checkpoint": row.get("last_checkpoint"),
                         "checkpoint_age_us": row.get("checkpoint_age_us")})
    return {"records": count, "malformed_records": malformed, "sampled_peak_rss_kib": peak_rss,
            "sampled_minimum_available_kib": minimum_available, "last_records": list(tail),
            "scope": "sampled process RSS, not total PS/PL memory or proof of OOM"}


def main():
    parser = argparse.ArgumentParser(description="Read-only proc/cgroup memory diagnostics; no hardware access")
    parser.add_argument("--pid", type=int, default=os.getpid())
    parser.add_argument("--output")
    parser.add_argument("--summarize")
    parser.add_argument("--duration", type=float, default=0)
    parser.add_argument("--interval", type=float, default=2)
    args = parser.parse_args()
    if args.summarize:
        print(json.dumps(summarize(args.summarize), indent=2))
        return
    if not args.output:
        parser.error("--output or --summarize required")
    if args.pid <= 0 or args.duration < 0 or args.interval <= 0:
        parser.error("positive pid/interval and nonnegative duration required")
    with open(args.output, "x") as output:
        try:
            kernel = subprocess.run(["dmesg"], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                    timeout=3, text=True)
            output.write(json.dumps({"kernel_log": kernel.stdout[-65536:], "error": kernel.stderr,
                                     "scope": "current boot only; not evidence from a previous boot"}) + "\n")
        except (OSError, subprocess.TimeoutExpired) as error:
            output.write(json.dumps({"kernel_log_unavailable": str(error)}) + "\n")
        deadline = time.monotonic() + args.duration
        while True:
            output.write(json.dumps(snapshot(args.pid)) + "\n")
            output.flush()
            if time.monotonic() >= deadline:
                break
            time.sleep(min(args.interval, max(0, deadline - time.monotonic())))


if __name__ == "__main__":
    main()
