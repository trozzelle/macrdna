"""Private CrossOver bottles. Never import a Steam profile or its registry."""

import hashlib
import json
import os
from pathlib import Path, PureWindowsPath
import re
import shutil
import stat
import subprocess
import tempfile
import uuid

import bench_satisfactory as sat

BASE = (
    Path(os.environ["MACRDNA_BENCH_BASE"]).expanduser().resolve()
    if os.environ.get("MACRDNA_BENCH_BASE")
    else (Path.home() / "Library/Application Support/macrdna/bench")
)
BOTTLES = Path.home() / "Library/Application Support/CrossOver/Bottles"
CROSSOVER_APP = Path("/Applications/CrossOver.app")
CROSSOVER_PREVIEW_APP = Path("/Applications/CrossOver Preview.app")
WINE_REL = Path("Contents/SharedSupport/CrossOver/bin/wine")
CROSSOVER = CROSSOVER_APP / WINE_REL
PREVIEW = CROSSOVER_PREVIEW_APP / WINE_REL

ICD_CLIENT_LIBS = (
    "libvulkan_radeon.dylib",
    "libmacrdna_wsi_metal.dylib",
    "libdrm_mlg.dylib",
    "libmlg_drm.dylib",
    "libmacrdna_metal.dylib",
)


def digest(path):
    hasher = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1024 * 1024), b""):
            hasher.update(block)
    return hasher.hexdigest()


def inside(root, path):
    if not path.resolve().is_relative_to(root.resolve()):
        raise RuntimeError(f"path escapes benchmark directory: {path}")
    return path


def resolve_bottle_dir(bottle_spec, bottles_root=None, env=None):
    """Resolve a CrossOver bottle name or path without mutating it."""
    if not bottle_spec:
        return None
    raw = str(bottle_spec)
    cand = Path(raw).expanduser()
    if "/" in raw or cand.is_dir():
        return cand
    env = os.environ if env is None else env
    search = []
    if env.get("CX_BOTTLE_PATH"):
        search.extend(
            Path(p).expanduser() for p in env["CX_BOTTLE_PATH"].split(":") if p
        )
    search.append(Path(bottles_root) if bottles_root else BOTTLES)
    for root in search:
        candidate = root / raw
        if (candidate / "system.reg").is_file() or candidate.is_dir():
            return candidate
    return search[0] / raw


def is_arm64_bottle(bottle_dir):
    """Return True when cxbottle.conf selects ARM64 WoW64 Wine."""
    if not bottle_dir:
        return False
    conf = Path(bottle_dir) / "cxbottle.conf"
    if not conf.is_file():
        return False
    try:
        text = conf.read_text(errors="replace")
    except OSError:
        return False
    return bool(re.search(r'(?im)^"WineArch"\s*=\s*"arm64"', text))


def crossover_wine_from_app(app_or_wine):
    """Accept either a .app bundle path or a direct wine binary path."""
    p = Path(app_or_wine).expanduser()
    if p.name.endswith(".app") or (p / WINE_REL).is_file():
        return p / WINE_REL
    return p


def resolve_crossover_wine(
    crossover_app=None, bottle=None, env=None, apps_root=None, bottles_root=None
):
    """Select CrossOver wine binary for ARM64 WoW64 (Preview) or Rosetta 2 bottles."""
    env = os.environ if env is None else env
    apps = Path(apps_root) if apps_root else Path("/Applications")
    preview_wine = apps / "CrossOver Preview.app" / WINE_REL
    rosetta_wine = apps / "CrossOver.app" / WINE_REL

    if crossover_app:
        return crossover_wine_from_app(crossover_app)
    if env.get("MACRDNA_CROSSOVER_APP"):
        return crossover_wine_from_app(env["MACRDNA_CROSSOVER_APP"])
    if env.get("MACRDNA_CROSSOVER_WINE"):
        return Path(env["MACRDNA_CROSSOVER_WINE"]).expanduser()

    bottle_dir = resolve_bottle_dir(bottle, bottles_root=bottles_root, env=env)
    if is_arm64_bottle(bottle_dir):
        return preview_wine
    if rosetta_wine.is_file():
        return rosetta_wine
    if preview_wine.is_file():
        return preview_wine
    return rosetta_wine


def dylib_archs(path):
    """Return Mach-O architecture slices using lipo, or None if unavailable."""
    lipo = shutil.which("lipo")
    if not lipo or not Path(path).is_file():
        return None
    r = subprocess.run(
        [lipo, "-archs", str(path)], capture_output=True, text=True, check=False
    )
    if r.returncode != 0:
        return None
    return r.stdout.split()


def wineloader_arch(wine):
    """Determine the architecture CrossOver's wineloader loads libvulkan into."""
    loader = Path(wine).with_name("wineloader")
    archs = dylib_archs(loader)
    if archs:
        if "x86_64" in archs:
            return "x86_64"
        if "arm64" in archs:
            return "arm64"
    return "arm64" if "Preview" in str(wine) else "x86_64"


def validate_fixture(root, workload):
    if workload != "satisfactory":
        raise RuntimeError(f"unsupported workload: {workload}")
    if root.is_symlink() or root.stat().st_uid != os.getuid():
        raise RuntimeError("refusing unowned or linked benchmark fixture")
    manifest = json.loads((root / "fixture.json").read_text())
    if manifest.get("workload") != workload or manifest.get("version") != 1:
        raise RuntimeError("unrecognized benchmark fixture")
    bottle = root / "bottle"
    drive = bottle / "drive_c"
    if (
        bottle.is_symlink()
        or drive.is_symlink()
        or not (bottle / "system.reg").is_file()
        or (bottle / "dosdevices/c:").resolve() != drive.resolve()
    ):
        raise RuntimeError("invalid benchmark bottle or drive mapping")
    for path in [
        "windows/system32",
        "windows/syswow64",
        sat.SAVED / sat.SETTINGS.parent,
        sat.SAVED / "SaveGames/common",
        sat.SAVED / "Logs",
        "macrdna-control",
    ]:
        inside(drive, drive / path)
    exe = Path(manifest["exe"])
    if not re.fullmatch(r"macrdna-[a-f0-9]{12}", exe.parts[0]) or ".." in exe.parts:
        raise RuntimeError("expected an isolated executable")
    if digest(inside(drive, drive / exe)) != manifest["exe_sha256"]:
        raise RuntimeError("benchmark executable has changed")
    for name, sha in manifest["seeds"].items():
        if digest(inside(root, root / name)) != sha:
            raise RuntimeError(f"benchmark input changed: {name}")
    return manifest


def loader_path(prefix, wine=None):
    """The installed universal Khronos loader; verify wineloader arch & ICD slices."""
    path = Path(prefix) / "apps/gaming/lib/libvulkan.1.dylib"
    try:
        with path.open("rb") as f:
            magic = f.read(4)
    except OSError:
        magic = b""
    if magic not in (b"\xca\xfe\xba\xbe", b"\xca\xfe\xba\xbf"):
        raise RuntimeError(
            f"install the gaming recipe with its universal Vulkan loader (not --no-vulkan-loader): {path}"
        )
    if wine is not None:
        arch = wineloader_arch(wine)
        loader_slices = dylib_archs(path)
        if loader_slices is not None and arch not in loader_slices:
            raise RuntimeError(
                f"Khronos Vulkan loader {path} lacks {arch} slice for {wine}"
            )
        missing_icd = []
        for lib in ICD_CLIENT_LIBS:
            lib_path = Path(prefix) / "lib" / lib
            if not lib_path.is_file():
                missing_icd.append(f"{lib} (missing)")
                continue
            slices = dylib_archs(lib_path)
            if slices is not None and arch not in slices:
                missing_icd.append(f"{lib} (has {' '.join(slices)}, needs {arch})")
        if missing_icd:
            raise RuntimeError(
                f"RADV/client libraries incompatible with {arch} wineloader: {', '.join(missing_icd)}"
            )
    return path


def clear_stale_pad(drive, exe):
    """Remove a leftover benchmark xinput1_4.dll link, and only that link.

    It must be a regular file sharing an inode with the private macrdna-control/pad.dll.
    Anything else is a game or unknown DLL and is never touched.
    """
    plugin = drive / Path(exe).parent / "xinput1_4.dll"
    pad = drive / "macrdna-control/pad.dll"
    try:
        found = plugin.lstat()
    except FileNotFoundError:
        return
    try:
        mine = pad.lstat()
    except FileNotFoundError:
        mine = None
    if not (
        stat.S_ISREG(found.st_mode)
        and mine
        and stat.S_ISREG(mine.st_mode)
        and os.path.samestat(found, mine)
    ):
        raise RuntimeError(
            f"refusing to replace an unrecognized xinput1_4.dll: {plugin}"
        )
    plugin.unlink()


def _supports_arm64_cxbottle(wine):
    wine_path = Path(wine)
    cxbottle = wine_path.with_name("cxbottle")
    if not cxbottle.is_file():
        return False
    if wine_path.with_name("wineserver-arm64").is_file():
        return True
    r = subprocess.run(
        [str(cxbottle), "--help"],
        capture_output=True,
        text=True,
        check=False,
        timeout=15,
    )
    return "--winearch" in (r.stdout + r.stderr)


def _wine_path_to_host(win_path, source_drive):
    """Map a Windows Steam library path from libraryfolders.vdf to a host Path."""
    cleaned = win_path.replace("\\\\", "\\").strip()
    if len(cleaned) < 2 or cleaned[1] != ":":
        return None
    drive_letter = cleaned[0].lower()
    rest = cleaned[2:].lstrip("\\/").replace("\\", "/")
    if drive_letter == "z":
        return Path("/") / rest
    if drive_letter == "c":
        cand = Path(source_drive) / rest
        if not cand.resolve().is_relative_to(Path(source_drive).resolve()):
            return None
        return cand
    return None


def resolve_steam_game_dir(source_drive, game_subdir, exe_rel):
    """Find a Steam game directory in drive_c or any library listed in libraryfolders.vdf."""
    source_drive = Path(source_drive)
    steamapps = source_drive / "Program Files (x86)/Steam/steamapps"
    default_game = steamapps / "common" / game_subdir
    if (default_game / exe_rel).is_file():
        return default_game
    vdf = steamapps / "libraryfolders.vdf"
    if vdf.is_file() and not vdf.is_symlink():
        text = vdf.read_text(encoding="utf-8", errors="replace")
        for match in re.finditer(r'"path"\s+"([^"]+)"', text):
            lib_host = _wine_path_to_host(match.group(1), source_drive)
            if lib_host is None:
                continue
            cand = lib_host / "steamapps/common" / game_subdir
            if (cand / exe_rel).is_file():
                return cand
    return default_game


def prepare(root, args, wine):
    if root.exists():
        raise RuntimeError(f"fixture already exists; choose a new --scene: {root}")
    if args.workload != "satisfactory":
        raise ValueError(f"unsupported workload: {args.workload}")
    if not args.source_bottle or not args.save:
        raise ValueError("prepare requires --source-bottle NAME and --save NAME")
    source_bottle = resolve_bottle_dir(args.source_bottle)
    source = source_bottle.resolve() / "drive_c"
    exe = sat.EXE
    game = resolve_steam_game_dir(source, "Satisfactory", exe)
    saves = source / sat.SAVED / "SaveGames"
    matches = [p for p in saves.glob("*/*.sav") if p.stem == args.save]
    if len(matches) != 1:
        raise ValueError(
            "expected exactly one matching .sav; specify its name without the extension"
        )
    seeds = {"seed.sav": matches[0], "seed.ini": source / sat.SAVED / sat.SETTINGS}
    if not (game / exe).is_file() or root.is_relative_to(game.resolve()):
        raise ValueError(f"invalid game source: {game}")
    if game.is_symlink() or any(p.is_symlink() for p in game.rglob("*")):
        raise RuntimeError(
            "game directory contains symbolic links; refusing an unisolated clone"
        )
    want_arm64 = is_arm64_bottle(source_bottle) or wineloader_arch(wine) == "arm64"
    root.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    with tempfile.TemporaryDirectory(prefix=".prepare-", dir=root.parent) as tmp:
        stage = Path(tmp)
        bottle = stage / "bottle"
        drive = bottle / "drive_c"
        for name, src in seeds.items():
            shutil.copyfile(src, stage / name)
        create_cmd = [
            str(wine.with_name("cxbottle")),
            "--bottle",
            str(bottle),
            "--create",
            "--template",
            "win11_64" if want_arm64 else "win10_64",
        ]
        if want_arm64:
            if not _supports_arm64_cxbottle(wine):
                raise RuntimeError(
                    "CrossOver Preview is required to create an ARM64 bottle"
                )
            create_cmd.extend(["--winearch", "arm64"])
        create_cmd.extend(
            [
                "--param",
                "Bottle:MenuMode=ignore",
                "--param",
                "Bottle:AssocMode=ignore",
            ]
        )
        subprocess.run(create_cmd, check=True, stdout=2, timeout=120)
        if want_arm64 and not is_arm64_bottle(bottle):
            raise RuntimeError("CrossOver Preview did not create an ARM64 bottle")
        subdir = "macrdna-" + uuid.uuid4().hex[:12]
        same_fs = os.stat(game).st_dev == os.stat(drive).st_dev
        cp_flags = "-cR" if same_fs else "-R"
        subprocess.run(
            ["/bin/cp", cp_flags, game, drive / subdir],
            check=True,
            timeout=300 if same_fs else 900,
        )
        # Use the same installed Visual C++ runtime, not the source registry or Steam.
        for pattern in ["msvcp140*.dll", "vcruntime140*.dll"]:
            for dll in (source / "windows/system32").glob(pattern):
                shutil.copyfile(dll, drive / "windows/system32" / dll.name)
        relative = Path(subdir) / exe
        manifest = {
            "version": 1,
            "workload": args.workload,
            "exe": str(relative),
            "exe_sha256": digest(drive / relative),
            "seeds": {name: digest(stage / name) for name in seeds},
        }
        (stage / "fixture.json").write_text(json.dumps(manifest, indent=2))
        validate_fixture(stage, args.workload)
        stage.rename(root)
    return manifest


def restore(root, args):
    saved = root / "bottle/drive_c" / sat.SAVED
    config = saved / sat.SETTINGS
    game_save = saved / "SaveGames/common" / f"{sat.SAVE}.sav"
    scalability = config.with_name("Scalability.ini")
    for target in [config, game_save, config.with_name("Engine.ini"), scalability]:
        inside(saved, target)
        target.parent.mkdir(parents=True, exist_ok=True)
        target.unlink(missing_ok=True)
    shutil.copyfile(root / "seed.sav", game_save)
    config.write_text(
        sat.settings(
            (root / "seed.ini").read_text(encoding="utf-8-sig"),
            *args.resolution,
            args.render_scale,
        )
    )
    # A saved quality preset can overwrite the requested screen percentage
    # on startup. Override that one key regardless of the selected tier.
    scalability.write_text(
        "".join(
            f"[TSRPreset@{tier}]\nr.ScreenPercentage={args.render_scale}\n"
            for tier in (0, 1, 2, 3, "Cine")
        )
    )
    config.with_name("Engine.ini").write_text(
        "[SystemSettings]\nt.IdleWhenNotForeground=0\nt.MaxFPS=0\nr.VSync=0\n"
        "Slate.RequireFocusForGamepadInput=0\n"
        "[CrashReportClient]\nbAgreeToCrashUpload=False\n"
    )
    log = saved / "Logs/FactoryGame.log"
    log.unlink(missing_ok=True)
    return log


def winpath(relative):
    return str(PureWindowsPath("C:/") / relative)
