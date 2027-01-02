"""Run isolated, repeatable Windows graphics workloads under CrossOver."""

import argparse
import datetime
import fcntl
import json
import os
from pathlib import Path
import re
import signal
from statistics import median, pstdev
import subprocess
import sys
import time
import uuid

import bench_fixture as fixture
import bench_route as route
import bench_session as session


def default_prefix():
    home = os.environ.get("MACRDNA_HOME")
    if home:
        return Path(home)
    return Path.home() / ".local/macrdna"


def options(argv=None):
    p = argparse.ArgumentParser(prog="macrdna gaming bench", description=__doc__)
    p.add_argument(
        "action", choices=["prepare", "run", "compare"], default="run", nargs="?"
    )
    p.add_argument(
        "targets",
        nargs="*",
        help="compare: optional positional baseline and candidate report paths",
    )
    p.add_argument("--prefix", type=Path, default=None, help=argparse.SUPPRESS)
    p.add_argument("--workload", choices=["satisfactory"], default="satisfactory")
    p.add_argument("--scene", help="private fixture name; default: factory-fixed")
    p.add_argument(
        "--source-bottle",
        help="prepare: source CrossOver bottle name or absolute path (read-only)",
    )
    p.add_argument(
        "--bottle",
        help="CrossOver bottle name or path (read-only hint for prepare or CrossOver auto-detection)",
    )
    p.add_argument("--save", help="prepare: exact save name without .sav")
    p.add_argument(
        "--crossover-app",
        type=Path,
        default=None,
        help="CrossOver.app or CrossOver Preview.app bundle (or wine binary); "
        "default: $MACRDNA_CROSSOVER_APP, else auto-detect Preview for ARM64 WoW64",
    )
    p.add_argument("--apis", default="dx12,dx11,vulkan")
    p.add_argument(
        "--route", help="factory, still, or JSON file with gamepad waypoints"
    )
    p.add_argument(
        "--display", type=int, default=2, help="Windows display number (default: 2)"
    )
    p.add_argument("--resolution", default="1280x800")
    p.add_argument(
        "--render-scale", type=int, default=100, help="Satisfactory screen percentage"
    )
    p.add_argument(
        "--warmup",
        type=int,
        default=30,
        help="stable presentation seconds after world load",
    )
    p.add_argument(
        "--duration", type=int, default=10, help="measurement seconds at each viewpoint"
    )
    p.add_argument(
        "--timeout", type=int, default=180, help="startup deadline including warmup"
    )
    p.add_argument("--repeat", "--repeats", dest="repeat", type=int, default=1)
    p.add_argument(
        "--variant", choices=["default", "no-descriptor-buffer"], default="default"
    )
    p.add_argument(
        "--env",
        action="append",
        default=[],
        metavar="KEY=VALUE",
        help="set a game environment variable (RADV_, VKD3D_, DXVK_, MESA_, AMD_ or MACRDNA_ only); "
        "repeatable and recorded in the report",
    )
    p.add_argument(
        "--game-arg",
        action="append",
        default=[],
        metavar="ARG",
        help="append a game argument, written as --game-arg=-flag; repeatable and "
        "recorded in the report",
    )
    p.add_argument(
        "--diagnostic", action="store_true", help="sample daemon and wineserver stacks"
    )
    p.add_argument(
        "--screenshot",
        action="store_true",
        help="keep game-window screenshots for each viewpoint",
    )
    p.add_argument(
        "--foreground",
        action="store_true",
        help="require foreground instead of background focus",
    )
    p.add_argument(
        "--daemon-log",
        type=Path,
        default=Path.home() / "Library/Logs/macrdna/macrdnad.log",
    )
    p.add_argument("--out", type=Path, default=None, help="explicit output directory")
    p.add_argument("--baseline", type=Path)
    p.add_argument("--candidate", type=Path)
    p.add_argument(
        "--dry-run",
        action="store_true",
        help="print the requested matrix without touching the bottle or GPU (no effect on compare)",
    )
    p.add_argument("--json", action="store_true")
    args = p.parse_args(argv)
    args.prefix = (args.prefix or default_prefix()).expanduser()
    args.scene = args.scene or "factory-fixed"
    if not re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9._-]{0,63}", args.scene):
        p.error("invalid scene name")
    if not re.fullmatch(r"[1-9]\d{1,4}x[1-9]\d{1,4}", args.resolution):
        p.error("expected WIDTHxHEIGHT, for example 1280x800")
    args.resolution = tuple(map(int, args.resolution.split("x")))
    args.apis = [a for a in args.apis.split(",") if a]
    if (
        not args.apis
        or set(args.apis) - {"dx11", "dx12", "vulkan"}
        or len(set(args.apis)) != len(args.apis)
    ):
        p.error("specify distinct APIs from dx11,dx12,vulkan")
    if not (
        1 <= args.display <= 64
        and 1 <= args.render_scale <= 200
        and 1 <= args.repeat <= 100
        and 1 <= args.duration <= 3600
        and 0 <= args.warmup < args.timeout <= 3600
    ):
        p.error("invalid display, render scale, repeat count or timing settings")
    if args.action == "prepare" and not args.source_bottle and args.bottle:
        args.source_bottle = args.bottle
    if args.action != "prepare" and (args.source_bottle or args.save):
        p.error("use prepare to import a workload")
    if args.action == "compare":
        if args.targets:
            if len(args.targets) != 2 or args.baseline or args.candidate:
                p.error(
                    "compare accepts either <baseline> <candidate> or --baseline/--candidate"
                )
            args.baseline = Path(args.targets[0])
            args.candidate = Path(args.targets[1])
        if not (args.baseline and args.candidate):
            p.error(
                "compare requires --baseline and --candidate (or two positional paths)"
            )
    elif args.targets:
        p.error(f"unexpected positional arguments: {' '.join(args.targets)}")
    try:
        args.env = session.parse_env(args.env)
        args.game_arg = session.check_game_args(args.game_arg)
    except ValueError as error:
        p.error(str(error))
    try:
        args.route = route.load(args.route or "factory")
    except (OSError, ValueError) as error:
        p.error(str(error))
    return args


def summary(report):
    runs = report["runs"]
    if (
        not report["measurements_ok"]
        or not runs
        or not all(r["measurements_ok"] for r in runs)
        or [r["api"] for r in runs] != report["expected"]
    ):
        raise RuntimeError("incomplete or failed matrix")
    if len({r["daemon_build_id"] for r in runs}) != 1:
        raise RuntimeError("daemon build changed within matrix")
    result = {}
    for api in sorted({r["api"] for r in runs}):
        group = [r for r in runs if r["api"] == api]
        result[api] = {}
        for step in report["scenario"]["route"]:
            name = step["name"]
            views = [r["views"][name] for r in group]
            rates = [v["fps"] for v in views]
            if min(rates) <= 0 or len({v["present_mode"] for v in views}) != 1:
                raise RuntimeError("invalid FPS or inconsistent presentation mode")
            for view in views:
                route.check_view(
                    group[0]["views"][name]["view"], view["view"], f"{api}/{name}"
                )
            result[api][name] = {
                "runs": len(group),
                "fps": median(rates),
                "fps_stddev": round(pstdev(rates), 3),
                "p95_ms": median(v["frametime_ms"]["p95"] for v in views),
            }
            if "ms" in step:
                result[api][name]["approach_fps"] = median(
                    v["motion"]["wsi"]["fps"] for v in views
                )
    return result


def load_report(path):
    p = Path(path)
    if p.is_file():
        return json.loads(p.read_text())
    if p.is_dir():
        return json.loads((p / "report.json").read_text())
    return json.loads((fixture.BASE / "results" / p / "report.json").read_text())


def detect_mismatches(a, b):
    """Compare runtime_sha256, daemon_build_id, and overrides across two reports."""
    sha_diffs = []
    sha_a = a.get("runtime_sha256", {})
    sha_b = b.get("runtime_sha256", {})
    for key in sorted(set(sha_a) | set(sha_b)):
        if sha_a.get(key) != sha_b.get(key):
            sha_diffs.append(
                {
                    "binary": key,
                    "baseline": sha_a.get(key),
                    "candidate": sha_b.get(key),
                }
            )

    bids_a = sorted(
        {
            r.get("daemon_build_id")
            for r in a.get("runs", [])
            if r.get("daemon_build_id")
        }
    )
    bids_b = sorted(
        {
            r.get("daemon_build_id")
            for r in b.get("runs", [])
            if r.get("daemon_build_id")
        }
    )
    daemon_mismatch = None
    if bids_a != bids_b:
        daemon_mismatch = {"baseline": bids_a, "candidate": bids_b}

    env_a = a.get("overrides", {}).get("env", {})
    env_b = b.get("overrides", {}).get("env", {})
    env_diffs = []
    for key in sorted(set(env_a) | set(env_b)):
        if env_a.get(key) != env_b.get(key):
            env_diffs.append(
                {
                    "key": key,
                    "baseline": env_a.get(key),
                    "candidate": env_b.get(key),
                }
            )

    args_a = a.get("overrides", {}).get("game_args", [])
    args_b = b.get("overrides", {}).get("game_args", [])
    return {
        "runtime_sha256": sha_diffs,
        "daemon_build_id": daemon_mismatch,
        "env": env_diffs,
        "game_args": None
        if args_a == args_b
        else {"baseline": args_a, "candidate": args_b},
    }


def compare(a, b):
    if a["scenario"] != b["scenario"]:
        raise RuntimeError("incompatible scenes, inputs or measurement settings")
    before, after = summary(a), summary(b)
    if before.keys() != after.keys():
        raise RuntimeError("API sets differ")
    results = {}
    for api, group in before.items():
        results[api] = {}
        first, second = (next(r for r in m["runs"] if r["api"] == api) for m in (a, b))
        for name, old in group.items():
            v1, v2 = first["views"][name], second["views"][name]
            if v1["present_mode"] != v2["present_mode"]:
                raise RuntimeError("presentation modes differ")
            route.check_view(v1["view"], v2["view"], f"{api}/{name}")
            new = after[api][name]
            entry = {
                "baseline": old,
                "candidate": new,
                "fps_delta": round(new["fps"] - old["fps"], 2),
                "fps_change_pct": round(100 * (new["fps"] / old["fps"] - 1), 2),
                "p95_delta_ms": round(new["p95_ms"] - old["p95_ms"], 2),
            }
            if "approach_fps" in old and "approach_fps" in new:
                entry["approach_fps_change_pct"] = round(
                    100 * (new["approach_fps"] / old["approach_fps"] - 1), 2
                )
            results[api][name] = entry
    return results


def format_compare_table(report):
    """Format human-readable mismatch warnings and per-view delta table."""
    lines = []
    mismatches = report.get("mismatches", {})
    if mismatches.get("daemon_build_id"):
        d = mismatches["daemon_build_id"]
        lines.append(
            f"MISMATCH daemon_build_id: baseline={d['baseline']} candidate={d['candidate']}"
        )
    for item in mismatches.get("runtime_sha256", []):
        b = (item["baseline"] or "missing")[:12]
        c = (item["candidate"] or "missing")[:12]
        lines.append(f"MISMATCH runtime_sha256 {item['binary']}: {b} -> {c}")
    for item in mismatches.get("env", []):
        lines.append(
            f"MISMATCH --env {item['key']}: {item['baseline']!r} -> {item['candidate']!r}"
        )
    if mismatches.get("game_args"):
        g = mismatches["game_args"]
        lines.append(f"MISMATCH --game-arg: {g['baseline']!r} -> {g['candidate']!r}")

    lines.append(
        f"{'API':<8} {'View':<12} {'Base FPS':>9} {'Cand FPS':>9} {'Delta %':>9} {'Base p95':>9} {'Cand p95':>9}"
    )
    lines.append("-" * 71)
    for api, views in report.get("comparison", {}).items():
        for view, row in views.items():
            b = row["baseline"]
            c = row["candidate"]
            lines.append(
                f"{api:<8} {view:<12} {b['fps']:>9.2f} {c['fps']:>9.2f} "
                f"{row['fps_change_pct']:>+8.2f}% {b['p95_ms']:>8.2f}m {c['p95_ms']:>8.2f}m"
            )
    return "\n".join(lines)


def daemon_pid(args):
    status = json.loads(
        subprocess.check_output(
            [args.prefix / "bin/macrdna-stat", "--json"], timeout=10
        )
    )
    if not status.get("ok") or not str(status.get("pci_id", "")).lower().startswith(
        "1002:"
    ):
        raise RuntimeError("expected a running AMD RDNA daemon")
    pids = subprocess.check_output(
        ["/usr/bin/pgrep", "-x", "macrdnad"], text=True
    ).split()
    if len(pids) != 1:
        raise RuntimeError("expected one running macrdnad")
    pid = int(pids[0])
    files = subprocess.check_output(
        ["/usr/sbin/lsof", "-nP", "-a", "-p", str(pid), "-U", "-Fn"], text=True
    )
    sock = Path(os.environ.get("MACRDNA_SOCKET", "/tmp/macrdnad.sock")).resolve()
    if not any(
        Path(p[1:]).resolve() == sock for p in files.splitlines() if p.startswith("n/")
    ):
        raise RuntimeError("macrdnad does not own the target socket")
    args.daemon_log.stat()
    return pid, status["pci_id"], status.get("product_name", "AMD GPU")


def run_matrix(root, args, wine):
    loader = fixture.loader_path(args.prefix, wine=wine)
    manifest = fixture.validate_fixture(root, args.workload)
    daemon, gpu, gpu_name = daemon_pid(args)
    drive = root / "bottle/drive_c"
    if session.game_pid(fixture.winpath(manifest["exe"])):
        raise RuntimeError("benchmark game is already running")
    # A private wineserver lingers briefly after a clean exit; wait for it.
    for _ in range(20):
        if not session.server_pid(root / "bottle"):
            break
        time.sleep(0.5)
    else:
        raise RuntimeError("benchmark bottle still has a running wineserver")
    plugin = drive / Path(manifest["exe"]).parent / "xinput1_4.dll"
    fixture.clear_stale_pad(drive, manifest["exe"])
    controller = session.compile_controller(drive, True)
    started = datetime.datetime.now(datetime.timezone.utc)
    if args.out is not None:
        result = args.out.expanduser()
        if result.exists() and any(result.iterdir()):
            raise RuntimeError(f"output directory is not empty: {result}")
        result.mkdir(parents=True, exist_ok=True)
    else:
        result = (
            fixture.BASE
            / "results"
            / (started.strftime("%Y%m%dT%H%M%SZ-") + uuid.uuid4().hex[:8])
        )
        result.mkdir(parents=True)
    scenario = {
        k: getattr(args, k)
        for k in (
            "scene",
            "workload",
            "resolution",
            "render_scale",
            "warmup",
            "duration",
            "display",
            "foreground",
            "diagnostic",
            "route",
        )
    }
    scenario.update(
        gpu=gpu,
        gpu_name=gpu_name,
        seeds=manifest["seeds"],
        exe_sha256=manifest["exe_sha256"],
        scale_control="scalability-and-saved-setting",
    )
    binaries = [
        "lib/libvulkan_radeon.dylib",
        "lib/libmacrdna_wsi_metal.dylib",
        "lib/libdrm_mlg.dylib",
        "lib/libmlg_drm.dylib",
        "apps/gaming/dlls/dxvk/x64/d3d11.dll",
        "apps/gaming/dlls/dxvk/x64/dxgi.dll",
        "apps/gaming/dlls/vkd3d-proton/x64/d3d12core.dll",
    ]
    report = {
        "ok": False,
        "measurements_ok": False,
        "expected": args.apis * args.repeat,
        "exit_failures": [],
        "started": started.isoformat(),
        "directory": str(result),
        "scenario": scenario,
        "gpu_name": gpu_name,
        "daemon_build_id": None,
        "variant": args.variant,
        "overrides": {"env": args.env, "game_args": args.game_arg},
        "runs": [],
        "job": os.getenv("MACRDNA_GPU_JOB_ID"),
        "runtime_sha256": {
            path: fixture.digest(args.prefix / path) for path in binaries
        }
        | {"apps/gaming/lib/libvulkan.1.dylib": fixture.digest(loader)},
        "crossover_wine": str(wine),
        "wineloader_arch": fixture.wineloader_arch(wine),
        "environment": session.environment(wine, args)["CX_ENV"],
    }
    print(f"Benchmark: {result}", file=sys.stderr, flush=True)
    linked = False
    try:
        # Exclusive create: never replace a game's own XInput implementation.
        os.link(drive / "macrdna-control/pad.dll", plugin)
        linked = True
        for i in range(args.repeat):
            for api in args.apis:
                label = f"{i + 1:02d}-{api}"
                print(f"{label}: launching", file=sys.stderr, flush=True)
                row = {"api": api, "measurements_ok": False, "artifacts": label}
                report["runs"].append(row)
                game = session.Session(
                    root,
                    manifest["exe"],
                    result / label,
                    args,
                    wine,
                    controller,
                    daemon,
                )
                row.update(game.launch(api))
                row["measurements_ok"] = True
                if report["daemon_build_id"] is None:
                    report["daemon_build_id"] = row["daemon_build_id"]
                if not row["clean_exit"]:
                    error = f"{label}: process failed after engine shutdown ({row['exit_code']:#x}); GPU released"
                    report["exit_failures"].append(error)
                    print(error, file=sys.stderr, flush=True)
                rates = ", ".join(
                    f"{n} {v['fps']} FPS" for n, v in row["views"].items()
                )
                print(f"{label}: {rates}; released", file=sys.stderr, flush=True)
        report["summary"] = summary(dict(report, measurements_ok=True))
        report["measurements_ok"] = True
        report["ok"] = not report["exit_failures"]
    except (
        RuntimeError,
        OSError,
        subprocess.SubprocessError,
        ValueError,
        KeyboardInterrupt,
    ) as err:
        report["error"] = str(err) or "interrupted"
        print(f"benchmark failed: {report['error']}", file=sys.stderr)
    finally:
        if linked:
            plugin.unlink(missing_ok=True)
        partial = result / "report.partial"
        partial.write_text(json.dumps(report, indent=2) + "\n")
        partial.rename(result / "report.json")
    return report


def main(args):
    if args.action == "compare":
        reports = load_report(args.baseline), load_report(args.candidate)
        comparison = compare(*reports)
        mismatches = detect_mismatches(*reports)
        failures = dict(
            zip(("baseline", "candidate"), (r["exit_failures"] for r in reports))
        )
        out = {
            "ok": not any(failures.values()),
            "measurements_ok": True,
            "exit_failures": failures,
            "mismatches": mismatches,
            "configurations": {
                name: {
                    "variant": r.get("variant", "default"),
                    "daemon_build_id": r.get("daemon_build_id"),
                    "overrides": r.get("overrides", {"env": {}, "game_args": []}),
                }
                for name, r in zip(("baseline", "candidate"), reports)
            },
            "comparison": comparison,
        }
        print(format_compare_table(out), file=sys.stderr, flush=True)
        return out
    root = fixture.BASE / "fixtures" / args.scene
    bottle_hint = (
        args.source_bottle
        if args.action == "prepare"
        else (args.bottle or (root / "bottle"))
    )
    wine = fixture.resolve_crossover_wine(
        crossover_app=args.crossover_app,
        bottle=bottle_hint,
    )
    if args.dry_run:
        return {
            "ok": True,
            "action": args.action,
            "prefix": str(args.prefix),
            "fixture": str(root),
            "wine": str(wine),
            "wineloader_arch": fixture.wineloader_arch(wine),
            "runs": args.apis * args.repeat,
            "route": args.route,
            "resolution": args.resolution,
            "display": args.display,
            "variant": args.variant,
            "overrides": {"env": args.env, "game_args": args.game_arg},
            "environment": session.environment(wine, args)["CX_ENV"],
        }
    os.umask(0o077)
    if not wine.is_file():
        raise RuntimeError(
            f"CrossOver wine binary not found: {wine}; pass --crossover-app or set MACRDNA_CROSSOVER_APP"
        )
    if args.action == "prepare":
        return {
            "ok": True,
            "directory": str(root),
            "fixture": fixture.prepare(root, args, wine),
        }
    if not root.is_dir():
        raise RuntimeError(
            f"run macrdna gaming bench prepare first; no fixture: {root}"
        )
    if not os.getenv("MACRDNA_GPU_JOB_ID"):
        cli = args.prefix / "bin/macrdna"
        os.execv(
            cli,
            [
                str(cli),
                "gpu",
                "run",
                "--device",
                "amd",
                "--label",
                "gaming-bench",
                "--",
                sys.executable,
                "-B",
                str(Path(__file__).resolve()),
                *sys.argv[1:],
            ],
        )
    if "r9700" not in os.getenv("MACRDNA_GPU_DEVICES", "").split(","):
        raise RuntimeError("the enclosing job did not reserve the AMD GPU")
    with (fixture.BASE / "bench.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        return run_matrix(root, args, wine)


STOP_SIGNALS = (signal.SIGTERM, signal.SIGINT, signal.SIGHUP, signal.SIGQUIT)


def interrupted(signum, frame):
    # Cleanup must finish inside the job's cancellation grace: ignore repeats.
    for sig in STOP_SIGNALS:
        signal.signal(sig, signal.SIG_IGN)
    raise KeyboardInterrupt


if __name__ == "__main__":
    for sig in STOP_SIGNALS:
        signal.signal(sig, interrupted)
    args = options()
    try:
        report = main(args)
    except (
        OSError,
        RuntimeError,
        ValueError,
        KeyError,
        subprocess.SubprocessError,
        KeyboardInterrupt,
    ) as exc:
        report = {"ok": False, "error": str(exc) or "interrupted"}
    print(json.dumps(report, indent=None if args.json else 2))
    sys.exit(0 if report["ok"] else 3 if report.get("measurements_ok") else 1)
