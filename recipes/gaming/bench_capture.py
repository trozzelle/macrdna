#!/usr/bin/env python3
"""Autonomous graphics profiling capture for the gaming recipe.

Reads the native WSI Metal shared-memory frame counters of one game process,
samples macrdna-stat and ps once per second, and pairs two SIGUSR1 daemon
diagnostics dumps around the window. Everything is validated before the
artifact directory is published; failures raise RuntimeError or OSError.
"""

import ctypes
import json
import mmap
import os
import re
import signal
import struct
import subprocess
import time
from pathlib import Path

SHM_MAGIC = 0x4D575349
SHM_VERSION = 1
SHM_RING = 1024
SHM_FMT = "/macrdna_wsi_stats_{}"
HDR_FMT = "<8I6Q"
HDR_SIZE = struct.calcsize(HDR_FMT)
TOTAL_SIZE = HDR_SIZE + SHM_RING * 8
MODE_NAMES = {0: "FIFO", 1: "MAILBOX", 2: "IMMEDIATE"}

DIAG_MARK = "[macrdnad] diagnostics:"
HEADER_RE = re.compile(
    r"\[macrdnad\] diagnostics:\s+version=(\S+)\s+build=(\S+)\s+uptime_ms=(\d+)"
)
DART_RE = re.compile(
    r"\[macrdnad\]\s+dart:\s+used=(\d+)\s+KiB\s+ceiling=(\d+)\s+KiB\s+"
    r"pool=(\d+)\s+KiB\s+peak=(\d+)\s+KiB\s+allocs=(\d+)\s+frees=(\d+)"
)
BAR0_RE = re.compile(
    r"\[macrdnad\][ \t]+bar0_traps:[ \t]+reads=(\d+)[ \t]+writes=(\d+)[ \t]+"
    r"irq_ticks=(\d+)[ \t]+irq_handled=(\d+)(?:[ \t]+vm_faults=(\d+))?[ \t]*(?:\r?\n|$)"
)
CLIENTS_HDR_RE = re.compile(r"\[macrdnad\]\s+clients:\s+total=(\d+)\s+active=(\d+)")
CLIENT_RE = re.compile(
    r"\[macrdnad\]\s+client\s+pid=(-?\d+)\s+\(([^)]*)\)\s+gpu=(\d+)\s+"
    r"(?:pasids=\S*\s+)?"
    r"ioctls=(\d+)\s+cs=(\d+)\s+age_ms=(\d+)"
)

_libc = None


def _shm_open(name):
    global _libc
    if _libc is None:
        _libc = ctypes.CDLL("/usr/lib/libSystem.B.dylib", use_errno=True)
        _libc.shm_open.argtypes = [ctypes.c_char_p, ctypes.c_int]
        _libc.shm_open.restype = ctypes.c_int
    return _libc.shm_open(name, os.O_RDONLY, ctypes.c_int(0))


def parse_shm_bytes(raw, mono_ns=None):
    """Parse a raw WSI shm buffer (8272 bytes) into a snapshot dict, or None."""
    if len(raw) < TOTAL_SIZE:
        return None
    hdr = struct.unpack_from(HDR_FMT, raw, 0)
    magic, ver, spid, gen1, w, h, pmode, all_zero_copy = hdr[:8]
    fenq, fp1, fdrop, fto, dmiss, ring_head = hdr[8:14]
    if magic != SHM_MAGIC or ver != SHM_VERSION or (gen1 & 1):
        return None
    ring = list(struct.unpack_from(f"<{SHM_RING}Q", raw, HDR_SIZE))
    last_ns = ring[(ring_head - 1) % SHM_RING] if ring_head > 0 else 0
    return {
        "mono_ns": time.clock_gettime_ns(time.CLOCK_MONOTONIC)
        if mono_ns is None
        else mono_ns,
        "pid": spid,
        "generation": gen1,
        "width": w,
        "height": h,
        "present_mode": MODE_NAMES.get(pmode, f"UNKNOWN({pmode})"),
        "all_zero_copy": bool(all_zero_copy),
        "ring_size": SHM_RING,
        "frames_enqueued": fenq,
        "frames_presented": fp1,
        "frames_dropped": fdrop,
        "fence_timeouts": fto,
        "drawable_misses": dmiss,
        "ring_head": ring_head,
        "last_present_ns": last_ns,
        "ring": ring,
    }


def snapshot(pid):
    """Return a consistent WSI shm snapshot for pid, or None if unavailable."""
    try:
        fd = _shm_open(SHM_FMT.format(int(pid)).encode("ascii"))
    except (OSError, AttributeError):
        return None
    if fd < 0:
        return None
    try:
        mm = mmap.mmap(fd, TOTAL_SIZE, access=mmap.ACCESS_READ)
    except (OSError, ValueError):
        os.close(fd)
        return None
    try:
        for _ in range(16):
            now_ns = time.clock_gettime_ns(time.CLOCK_MONOTONIC)
            raw = mm[:TOTAL_SIZE]
            snap = parse_shm_bytes(raw, mono_ns=now_ns)
            if snap is None:
                time.sleep(0.0005)
                continue
            hdr2 = struct.unpack_from(HDR_FMT, mm[:HDR_SIZE], 0)
            if (
                snap["generation"] == hdr2[3]
                and snap["frames_presented"] == hdr2[9]
                and snap["ring_head"] == hdr2[13]
            ):
                return snap
            time.sleep(0.0005)
        return None
    finally:
        mm.close()
        os.close(fd)


def _pct(sorted_vals, p):
    idx = min(
        len(sorted_vals) - 1, max(0, int(round(p / 100.0 * (len(sorted_vals) - 1))))
    )
    return round(sorted_vals[idx], 2)


class WsiWindow:
    """Accumulate ring timestamps across periodic snapshots of one process."""

    def __init__(self, pid, first):
        self.pid = pid
        self.first = self.prev = None
        self.all_zero_copy = True
        self.ts = []
        self.add(first)

    def add(self, s):
        if s is None:
            raise RuntimeError("WSI shared memory unavailable during the window")
        if s["pid"] != self.pid:
            raise RuntimeError(
                f"WSI snapshot belongs to pid {s['pid']}, expected {self.pid}"
            )
        if s["ring_size"] != SHM_RING:
            raise RuntimeError(f"WSI ring size {s['ring_size']} unsupported")
        self.all_zero_copy = self.all_zero_copy and bool(s.get("all_zero_copy", False))
        prev = self.prev
        if prev is None:
            self.first = self.prev = s
            if s["ring_head"] > 0:
                t = s["ring"][(s["ring_head"] - 1) % SHM_RING]
                if t <= 0:
                    raise RuntimeError("WSI ring has missing timestamps")
                self.ts.append(t)
            return
        first = self.first
        if s["generation"] != first["generation"]:
            raise RuntimeError(
                f"swapchain recreated during capture "
                f"(generation {first['generation']} -> {s['generation']})"
            )
        if (s["width"], s["height"]) != (first["width"], first["height"]):
            raise RuntimeError("swapchain size changed during capture")
        if s["present_mode"] != first["present_mode"]:
            raise RuntimeError("present mode changed during capture")
        for k in (
            "frames_enqueued",
            "frames_presented",
            "frames_dropped",
            "fence_timeouts",
            "drawable_misses",
            "ring_head",
        ):
            if s[k] < prev[k]:
                raise RuntimeError(
                    f"WSI counter {k} went backwards (process restarted?)"
                )
        if s["mono_ns"] <= prev["mono_ns"]:
            raise RuntimeError("non-positive WSI interval")
        if s["ring_head"] - prev["ring_head"] > SHM_RING:
            raise RuntimeError("WSI timestamp ring lost frames between snapshots")
        for seq in range(prev["ring_head"], s["ring_head"]):
            t = s["ring"][seq % SHM_RING]
            if t <= 0:
                raise RuntimeError("WSI ring has missing timestamps")
            if self.ts and t < self.ts[-1]:
                raise RuntimeError("WSI ring timestamps are not monotonic (ring loss)")
            self.ts.append(t)
        self.prev = s

    def result(self):
        first, last, ts = self.first, self.prev, self.ts
        elapsed_s = (last["mono_ns"] - first["mono_ns"]) / 1e9
        if elapsed_s <= 0:
            raise RuntimeError("non-positive WSI window")
        df = last["frames_presented"] - first["frames_presented"]
        if df < 2 or len(ts) < 2:
            raise RuntimeError(f"too few frames presented in window ({df})")
        ordered = sorted((b - a) / 1e6 for a, b in zip(ts, ts[1:]))
        span = (ts[-1] - ts[0]) / 1e9
        return {
            "pid": last["pid"],
            "width": last["width"],
            "height": last["height"],
            "present_mode": last["present_mode"],
            "all_zero_copy": self.all_zero_copy,
            "generation": last["generation"],
            "elapsed_s": round(elapsed_s, 3),
            "frames_enqueued": last["frames_enqueued"] - first["frames_enqueued"],
            "frames_presented": df,
            "frames_dropped": last["frames_dropped"] - first["frames_dropped"],
            "fence_timeouts": last["fence_timeouts"] - first["fence_timeouts"],
            "drawable_misses": last["drawable_misses"] - first["drawable_misses"],
            "fps": round(df / elapsed_s, 2),
            "fps_ts_span": round((len(ts) - 1) / span, 2) if span > 0 else None,
            "frametime_ms": {
                "samples": len(ordered),
                "min": round(ordered[0], 2),
                "p50": _pct(ordered, 50),
                "p95": _pct(ordered, 95),
                "p99": _pct(ordered, 99),
                "max": round(ordered[-1], 2),
            },
        }


def parse_diag(text):
    """Parse the last macrdnad SIGUSR1 diagnostics block in text."""
    if text.count(DIAG_MARK) > 1:
        raise RuntimeError(
            "multiple daemon diagnostics blocks; refusing ambiguous capture"
        )
    idx = text.rfind(DIAG_MARK)
    if idx < 0:
        raise RuntimeError("daemon diagnostics block missing from log")
    block = text[idx:]
    hm = HEADER_RE.search(block)
    if not hm:
        raise RuntimeError("daemon diagnostics header line is incomplete")
    dm = DART_RE.search(block)
    bm = BAR0_RE.search(block)
    if not dm or not bm:
        raise RuntimeError("daemon diagnostics dart or bar0_traps line is missing")
    dart_vals = [int(x) for x in dm.groups()]
    bar0_reads, bar0_writes, irq_ticks, irq_handled, vm_faults = bm.groups()
    clients = [
        (int(pid), comm, bool(int(gpu)), int(ioctls), int(cs), int(age_ms))
        for pid, comm, gpu, ioctls, cs, age_ms in CLIENT_RE.findall(block)
    ]
    cm = CLIENTS_HDR_RE.search(block)
    if cm is None:
        raise RuntimeError("daemon diagnostics clients line is missing")
    expected_active = int(cm.group(2))
    if len(clients) != expected_active:
        raise RuntimeError(
            f"daemon diagnostics client row count mismatch "
            f"(active={expected_active}, parsed={len(clients)})"
        )
    return {
        "version": hm.group(1),
        "build": hm.group(2),
        "uptime_ms": int(hm.group(3)),
        "dart": {
            "used_kib": dart_vals[0],
            "ceiling_kib": dart_vals[1],
            "pool_kib": dart_vals[2],
            "peak_kib": dart_vals[3],
            "allocs": dart_vals[4],
            "frees": dart_vals[5],
        },
        "bar0_traps": {
            "reads": int(bar0_reads),
            "writes": int(bar0_writes),
            "irq_ticks": int(irq_ticks),
            "irq_handled": int(irq_handled),
            "vm_faults": int(vm_faults) if vm_faults is not None else 0,
        },
        "clients": clients,
    }


def _diff(before, after, what, skip=()):
    out = {}
    for k, b in before.items():
        if k in skip:
            continue
        d = after[k] - b
        if d < 0:
            raise RuntimeError(f"{what} counter {k} went backwards (daemon restarted?)")
        out[k] = d
    return out


def _check_daemon(daemon_pid):
    r = subprocess.run(
        ["/bin/ps", "-ww", "-p", str(int(daemon_pid)), "-o", "comm="],
        capture_output=True,
        text=True,
        check=False,
    )
    if os.path.basename(r.stdout.strip()) != "macrdnad":
        raise RuntimeError(f"pid {daemon_pid} is not a macrdnad process")


def _request_diag(daemon_pid, log, tick=None, timeout=5.0):
    """Signal the validated daemon and return the diagnostics text appended to log."""
    _check_daemon(daemon_pid)
    offset = Path(log).stat().st_size
    os.kill(int(daemon_pid), signal.SIGUSR1)
    deadline = time.monotonic() + timeout
    last = -1
    while time.monotonic() < deadline:
        if tick:
            tick()
        time.sleep(0.1)
        with open(log, "rb") as f:
            f.seek(0, os.SEEK_END)
            size = f.tell()
            if size < offset:
                raise RuntimeError("daemon log was truncated")
            f.seek(offset)
            text = f.read().decode("utf-8", "replace")
        idx = text.rfind(DIAG_MARK)
        if (
            idx >= 0
            and HEADER_RE.search(text[idx:])
            and CLIENTS_HDR_RE.search(text[idx:])
            and size == last
        ):
            return text
        last = size
    raise RuntimeError("timed out waiting for daemon diagnostics")


def check_released(daemon_pid, log, pid, timeout=10.0):
    """Return None once the daemon reports no active client for pid."""
    deadline = time.monotonic() + timeout
    why = "no diagnostics"
    while True:
        try:
            diag = parse_diag(_request_diag(daemon_pid, log, timeout=3.0))
            held = [c for c in diag["clients"] if c[0] == pid]
            if not held:
                return None
            why = f"{len(held)} client(s)"
        except RuntimeError as e:
            if "not a macrdnad" in str(e):
                raise
            why = str(e)
        if time.monotonic() >= deadline:
            raise RuntimeError(f"pid {pid} still held by daemon after wait: {why}")
        time.sleep(0.5)


def _active_client(diag, pid, tag):
    if not any(c[0] == pid and c[2] for c in diag["clients"]):
        raise RuntimeError(
            f"daemon has no active GPU client for pid {pid} {tag} the window"
        )


def _ps_rows(pids):
    r = subprocess.run(
        [
            "/bin/ps",
            "-ww",
            "-p",
            ",".join(str(p) for p in pids),
            "-o",
            "pid=,pcpu=,rss=",
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    rows = {}
    for line in r.stdout.splitlines():
        parts = line.split()
        if len(parts) == 3:
            rows[int(parts[0])] = (float(parts[1]), int(parts[2]))
    return rows, r.stdout


def _stat_tick(prefix):
    r = subprocess.run(
        [str(Path(prefix) / "bin" / "macrdna-stat"), "--json"],
        capture_output=True,
        text=True,
        check=False,
        timeout=30,
    )
    if r.returncode != 0:
        raise RuntimeError(
            f"macrdna-stat failed ({r.returncode}): {r.stderr.strip()[:200]}"
        )
    try:
        doc = json.loads(r.stdout)
    except ValueError as e:
        raise RuntimeError(f"macrdna-stat emitted invalid JSON: {e}")
    if not doc.get("ok"):
        raise RuntimeError(f"macrdna-stat reported not ok: {doc.get('error')}")
    pci_id = doc.get("pci_id")
    if not isinstance(pci_id, str) or not pci_id.lower().startswith("1002:"):
        raise RuntimeError(f"macrdna-stat reports non-AMD PCI id {pci_id!r}")
    return doc


def _summ(vals):
    vals = [v for v in vals if isinstance(v, (int, float)) and not isinstance(v, bool)]
    if not vals:
        return None
    return {"min": min(vals), "max": max(vals), "avg": round(sum(vals) / len(vals), 2)}


def _start_sample(pid, duration, path):
    return subprocess.Popen(
        ["/usr/bin/sample", str(pid), str(duration), "1", "-file", str(path)],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )


def capture(prefix, out, pid, server_pid, daemon_pid, log, duration, diagnostic, tick):
    pid, daemon_pid = int(pid), int(daemon_pid)
    duration = int(duration)
    out = Path(out)
    if duration < 1:
        raise RuntimeError("duration must be at least 1 second")
    if out.exists():
        raise RuntimeError(f"capture output already exists: {out}")
    work = out.with_name(out.name + ".partial")
    if work.exists():
        raise RuntimeError(f"capture work directory already exists: {work}")
    work.mkdir(parents=True)
    procs = []
    try:
        result = _run_capture(
            Path(prefix),
            work,
            pid,
            server_pid,
            daemon_pid,
            log,
            duration,
            diagnostic,
            tick,
            procs,
        )
        os.rename(work, out)
        return result
    except BaseException:
        for p in procs:
            if p.poll() is None:
                p.kill()
                p.wait()
        raise


def _run_capture(
    prefix, work, pid, server_pid, daemon_pid, log, duration, diagnostic, tick, procs
):
    tick()
    text_before = _request_diag(daemon_pid, log, tick)
    diag_b = parse_diag(text_before)
    _active_client(diag_b, pid, "before")
    window = WsiWindow(pid, snapshot(pid))

    samples = []
    if diagnostic:
        samples.append((daemon_pid, work / "sample_daemon.txt"))
        if server_pid:
            samples.append((int(server_pid), work / "sample_server.txt"))
        for spid, path in samples:
            procs.append(_start_sample(spid, duration, path))

    watch = [pid, daemon_pid] + ([int(server_pid)] if server_pid else [])
    stats, cpu = [], {p: [] for p in watch}
    t0 = time.monotonic()
    with open(work / "macrdna_stat.jsonl", "w") as sf, open(work / "ps.txt", "w") as pf:
        for i in range(duration):
            tick()
            doc = _stat_tick(prefix)
            rows, raw = _ps_rows(watch)
            for p in (pid, daemon_pid):
                if p not in rows:
                    raise RuntimeError(f"pid {p} exited during capture")
            if server_pid and int(server_pid) not in rows:
                raise RuntimeError(f"server pid {server_pid} exited during capture")
            for p, (c, _rss) in rows.items():
                cpu[p].append(c)
            sf.write(json.dumps(doc, sort_keys=True) + "\n")
            pf.write(f"=== t={i + 1}s ===\n{raw}")
            stats.append(doc)
            deadline = t0 + i + 1
            while True:
                left = deadline - time.monotonic()
                if left <= 0:
                    break
                time.sleep(min(left, 0.5))
                tick()
                window.add(snapshot(pid))

    window.add(snapshot(pid))
    wsi, ts = window.result(), window.ts
    text_after = _request_diag(daemon_pid, log, tick)
    diag_a = parse_diag(text_after)
    _active_client(diag_a, pid, "after")
    if diag_b["build"] != diag_a["build"]:
        raise RuntimeError(
            f"daemon build changed during capture: {diag_b['build']} -> {diag_a['build']}"
        )

    dart_delta = _diff(
        diag_b["dart"],
        diag_a["dart"],
        "dart",
        skip=("used_kib", "ceiling_kib", "pool_kib", "peak_kib"),
    )
    bar0_delta = _diff(diag_b["bar0_traps"], diag_a["bar0_traps"], "bar0_traps")

    c_before = next((c for c in diag_b["clients"] if c[0] == pid and c[2]), None)
    c_after = next((c for c in diag_a["clients"] if c[0] == pid and c[2]), None)
    client_delta = None
    if c_before and c_after:
        di = c_after[3] - c_before[3]
        dc = c_after[4] - c_before[4]
        if di < 0 or dc < 0:
            raise RuntimeError("client ioctl/cs counter went backwards")
        client_delta = {"ioctls": di, "cs": dc}

    for spid, path in samples:
        proc = procs[[s[0] for s in samples].index(spid)]
        try:
            rc = proc.wait(timeout=duration + 30)
        except subprocess.TimeoutExpired:
            raise RuntimeError(f"sample of pid {spid} did not finish")
        if rc != 0 or not path.is_file() or path.stat().st_size == 0:
            raise RuntimeError(f"sample of pid {spid} failed (rc={rc})")

    (work / "macrdnad_diag.txt").write_text(text_before + text_after)
    with open(work / "wsi_intervals.json", "w") as f:
        json.dump(
            {
                "timestamps_ns": ts,
                "intervals_ms": [round((b - a) / 1e6, 4) for a, b in zip(ts, ts[1:])],
            },
            f,
        )

    def strip(s):
        return {k: v for k, v in s.items() if k != "ring"}

    (work / "wsi_stats.json").write_text(
        json.dumps(
            {"delta": wsi, "before": strip(window.first), "after": strip(window.prev)},
            indent=2,
        )
        + "\n"
    )

    result = dict(wsi)
    result.update(
        {
            "daemon_build_id": diag_a["build"],
            "daemon_pid": daemon_pid,
            "game_pid": pid,
            "duration_s": duration,
            "ps_cpu_avg": {
                str(p): round(sum(v) / len(v), 1) for p, v in cpu.items() if v
            },
            "macrdna_stat": {
                "gpu_load_pct": _summ([d.get("gpu_load_pct") for d in stats]),
                "gpu_power_w": _summ([d.get("gpu_power_w") for d in stats]),
                "gfx_sclk_mhz": _summ([d.get("gfx_sclk_mhz") for d in stats]),
                "gfx_mclk_mhz": _summ([d.get("gfx_mclk_mhz") for d in stats]),
                "gpu_temp_c": _summ([d.get("gpu_temp_c") for d in stats]),
                "vram_used_bytes": _summ([d.get("vram_used_bytes") for d in stats]),
                "gtt_used_bytes": _summ([d.get("gtt_used_bytes") for d in stats]),
                "dart_used_bytes": _summ([d.get("dart_used_bytes") for d in stats]),
            },
            "dart_delta": dart_delta,
            "bar0_traps_delta": bar0_delta,
            "client_delta": client_delta,
            "sampled": [s[0] for s in samples],
        }
    )
    (work / "capture.json").write_text(json.dumps(result, indent=2) + "\n")
    return result
