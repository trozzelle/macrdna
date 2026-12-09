#!/usr/bin/env python3
"""Zero-dependency discovery helper for macrdna on macOS.

SPDX-License-Identifier: MIT

Locates an installed macrdna prefix, daemon socket, Vulkan ICD, ROCm sysroot,
and runtime shared libraries using the same 4-tier order as <macrdna/discover.h>:
  1. Environment overrides (MACRDNA_HOME, MACRDNA_SOCKET, MACRDNA_HIP_LIB,
     MACRDNA_HSA_LIB, MACRDNA_ROCM_PATH, VK_DRIVER_FILES, VK_ICD_FILENAMES)
  2. User pointer:   ~/.config/macrdna/sdk.json
  3. System pointer: /Library/Application Support/macrdna/sdk.json
  4. Well-known prefixes:
       /opt/macrdna
       /opt/homebrew/opt/macrdna/libexec
       /usr/local/opt/macrdna/libexec
       ~/.local/macrdna
"""

from __future__ import annotations

import ctypes
import dataclasses
import errno
import json
import os
import socket
import stat
import sys
from pathlib import Path
from typing import Any, Dict, Iterable, List, Optional, Tuple

MAX_CONFIG_BYTES = 65536
DEFAULT_SOCKET = "/tmp/macrdnad.sock"
DEFAULT_SYSTEM_CONFIG = "/Library/Application Support/macrdna/sdk.json"


@dataclasses.dataclass(frozen=True)
class MacrdnaInstall:
    source: str
    version: str
    prefix: str
    socket_path: str
    vk_icd: Optional[str]
    rocm_path: Optional[str]
    hipcc: Optional[str]
    pkgconfig_dir: Optional[str]
    cmake_dir: Optional[str]
    vulkan_lib: Optional[str]
    hip_lib: Optional[str]
    hsa_lib: Optional[str]
    drm_lib: Optional[str]
    drm_compat_lib: Optional[str]
    metal_lib: Optional[str]

    def to_dict(self) -> Dict[str, Any]:
        libs: Dict[str, str] = {}
        if self.vulkan_lib:
            libs["vulkan"] = self.vulkan_lib
        if self.hip_lib:
            libs["hip"] = self.hip_lib
        if self.hsa_lib:
            libs["hsa"] = self.hsa_lib
        if self.drm_lib:
            libs["drm"] = self.drm_lib
        if self.drm_compat_lib:
            libs["drm_compat"] = self.drm_compat_lib
        if self.metal_lib:
            libs["metal"] = self.metal_lib

        out: Dict[str, Any] = {
            "source": self.source,
            "version": self.version,
            "prefix": self.prefix,
            "socket": self.socket_path,
            "libs": libs,
        }
        if self.vk_icd:
            out["vk_icd"] = self.vk_icd
        if self.rocm_path:
            out["rocm_path"] = self.rocm_path
        if self.hipcc:
            out["hipcc"] = self.hipcc
        if self.pkgconfig_dir:
            out["pkgconfig_dir"] = self.pkgconfig_dir
        if self.cmake_dir:
            out["cmake_dir"] = self.cmake_dir
        return out


def _is_safe_abs_path(value: Any) -> bool:
    if not isinstance(value, str) or not value or "\x00" in value:
        return False
    if not value.startswith("/") or len(value) >= 1024:
        return False
    return ".." not in value.split("/")


def _normalize_prefix(prefix: str) -> str:
    norm = prefix.rstrip("/")
    return norm if norm else "/"


def _exists_file(path: str) -> bool:
    if not _is_safe_abs_path(path):
        return False
    try:
        return stat.S_ISREG(os.stat(path).st_mode)
    except OSError:
        return False


def _exists_dir(path: str) -> bool:
    if not _is_safe_abs_path(path):
        return False
    try:
        return stat.S_ISDIR(os.stat(path).st_mode)
    except OSError:
        return False


def _is_valid_prefix(prefix: str) -> bool:
    if not _is_safe_abs_path(prefix):
        return False
    norm = _normalize_prefix(prefix)
    return _exists_file(f"{norm}/lib/libmacrdna_metal.dylib") or _exists_file(
        f"{norm}/bin/macrdna"
    )


def _read_small_file(path: str) -> Optional[str]:
    if not _is_safe_abs_path(path):
        return None
    flags = os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_CLOEXEC", 0)
    try:
        fd = os.open(path, flags)
    except OSError:
        return None
    try:
        st = os.fstat(fd)
        if (
            not stat.S_ISREG(st.st_mode)
            or st.st_size <= 0
            or st.st_size > MAX_CONFIG_BYTES
        ):
            return None
        chunks = []
        total = 0
        while True:
            chunk = os.read(fd, 8192)
            if not chunk:
                break
            total += len(chunk)
            if total > MAX_CONFIG_BYTES:
                return None
            chunks.append(chunk)
        return b"".join(chunks).decode("utf-8")
    except (OSError, UnicodeDecodeError):
        return None
    finally:
        os.close(fd)


def _parse_sdk_json(path: str) -> Optional[Tuple[str, Optional[str], Optional[str]]]:
    raw = _read_small_file(path)
    if raw is None:
        return None
    try:
        data = json.loads(raw)
    except json.JSONDecodeError:
        return None
    if not isinstance(data, dict):
        return None
    prefix = data.get("prefix")
    if not isinstance(prefix, str) or not _is_valid_prefix(prefix):
        return None
    sock = data.get("socket")
    if not (isinstance(sock, str) and _is_safe_abs_path(sock)):
        sock = None
    ver = data.get("version")
    if not (isinstance(ver, str) and ver):
        ver = None
    return (_normalize_prefix(prefix), sock, ver)


def _first_existing_vk(value: str) -> Optional[str]:
    for entry in value.split(":"):
        if entry and _exists_file(entry):
            return entry
    return None


def _build_install(
    prefix: str,
    source: str,
    cfg_socket: Optional[str],
    cfg_version: Optional[str],
    ignore_env: bool,
) -> MacrdnaInstall:
    norm = _normalize_prefix(prefix)

    def opt_file(rel: str) -> Optional[str]:
        p = f"{norm}/{rel}"
        return p if _exists_file(p) else None

    def opt_dir(rel: str) -> Optional[str]:
        p = f"{norm}/{rel}"
        return p if _exists_dir(p) else None

    version = cfg_version or ""
    if not version:
        vraw = _read_small_file(f"{norm}/share/macrdna/VERSION")
        if vraw:
            version = vraw.strip()

    sock = (
        cfg_socket if (cfg_socket and _is_safe_abs_path(cfg_socket)) else DEFAULT_SOCKET
    )
    vk_icd = opt_file("share/vulkan/icd.d/radeon_icd.json")
    rocm_path = opt_dir("share/macrdna/rocm-sysroot/opt/rocm-7.0.0")
    hipcc = opt_file("bin/macrdna-hipcc")
    pkgconfig_dir = opt_dir("lib/pkgconfig")
    cmake_dir = opt_dir("lib/cmake/macrdna")
    vulkan_lib = opt_file("lib/libvulkan_radeon.dylib")
    hip_lib = opt_file("lib/libamdhip64.dylib")
    hsa_lib = opt_file("lib/libhsa-runtime64.dylib")
    drm_lib = opt_file("lib/libmlg_drm.dylib")
    drm_compat_lib = opt_file("lib/libdrm_mlg.dylib")
    metal_lib = opt_file("lib/libmacrdna_metal.dylib")

    if not ignore_env:
        env_sock = os.environ.get("MACRDNA_SOCKET")
        if env_sock and _is_safe_abs_path(env_sock):
            sock = env_sock
        env_hip = os.environ.get("MACRDNA_HIP_LIB")
        if env_hip and _exists_file(env_hip):
            hip_lib = env_hip
        env_hsa = os.environ.get("MACRDNA_HSA_LIB")
        if env_hsa and _exists_file(env_hsa):
            hsa_lib = env_hsa
        env_rocm = os.environ.get("MACRDNA_ROCM_PATH")
        if env_rocm and _exists_dir(env_rocm):
            rocm_path = env_rocm
        env_vk = os.environ.get("VK_DRIVER_FILES") or os.environ.get("VK_ICD_FILENAMES")
        if env_vk:
            chosen = _first_existing_vk(env_vk)
            if chosen:
                vk_icd = chosen

    return MacrdnaInstall(
        source=source,
        version=version,
        prefix=norm,
        socket_path=sock,
        vk_icd=vk_icd,
        rocm_path=rocm_path,
        hipcc=hipcc,
        pkgconfig_dir=pkgconfig_dir,
        cmake_dir=cmake_dir,
        vulkan_lib=vulkan_lib,
        hip_lib=hip_lib,
        hsa_lib=hsa_lib,
        drm_lib=drm_lib,
        drm_compat_lib=drm_compat_lib,
        metal_lib=metal_lib,
    )


def discover(
    user_config: Optional[str] = None,
    system_config: Optional[str] = None,
    search_prefixes: Optional[Iterable[str]] = None,
    ignore_env: bool = False,
) -> Optional[MacrdnaInstall]:
    """Locate an installed macrdna SDK prefix and verify available runtimes."""
    if not ignore_env:
        env_home = os.environ.get("MACRDNA_HOME")
        if env_home and _is_valid_prefix(env_home):
            return _build_install(env_home, "env", None, None, ignore_env=False)

    if user_config is None:
        home = os.environ.get("HOME")
        if home and _is_safe_abs_path(home):
            user_config = str(Path(home) / ".config" / "macrdna" / "sdk.json")
        else:
            user_config = ""

    if user_config:
        parsed = _parse_sdk_json(user_config)
        if parsed is not None:
            return _build_install(
                parsed[0], "user_config", parsed[1], parsed[2], ignore_env=ignore_env
            )

    if system_config is None:
        system_config = DEFAULT_SYSTEM_CONFIG
    if system_config:
        parsed = _parse_sdk_json(system_config)
        if parsed is not None:
            return _build_install(
                parsed[0], "system_config", parsed[1], parsed[2], ignore_env=ignore_env
            )

    if search_prefixes is None:
        defaults = [
            "/opt/macrdna",
            "/opt/homebrew/opt/macrdna/libexec",
            "/usr/local/opt/macrdna/libexec",
        ]
        home = os.environ.get("HOME")
        if home and _is_safe_abs_path(home):
            defaults.append(str(Path(home) / ".local" / "macrdna"))
        candidates: Iterable[str] = defaults
    else:
        candidates = search_prefixes

    for cand in candidates:
        if _is_valid_prefix(cand):
            return _build_install(cand, "well_known", None, None, ignore_env=ignore_env)

    return None


def is_daemon_online(socket_path: Optional[str] = None) -> bool:
    """Return True if macrdnad is accepting connections on the UNIX socket."""
    sock_path = socket_path or DEFAULT_SOCKET
    if not _is_safe_abs_path(sock_path):
        return False
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    try:
        sock.setblocking(False)
        sock.connect(sock_path)
        return True
    except BlockingIOError:
        return True
    except OSError as exc:
        return exc.errno in (errno.EINPROGRESS, errno.EAGAIN)
    finally:
        sock.close()


def _load_library(
    install: Optional[MacrdnaInstall], attr: str, runtime_name: str
) -> ctypes.CDLL:
    inst = install if install is not None else discover()
    if inst is None:
        raise FileNotFoundError(
            "macrdna installation not found. Install macrdna or set MACRDNA_HOME."
        )
    lib_path = getattr(inst, attr)
    if not lib_path:
        raise FileNotFoundError(
            f"macrdna {runtime_name} library not found under {inst.prefix}. "
            f"Install it with `macrdna runtime install {runtime_name}`."
        )
    return ctypes.CDLL(lib_path, mode=ctypes.RTLD_GLOBAL)


def load_hip(install: Optional[MacrdnaInstall] = None) -> ctypes.CDLL:
    return _load_library(install, "hip_lib", "hip")


def load_hsa(install: Optional[MacrdnaInstall] = None) -> ctypes.CDLL:
    return _load_library(install, "hsa_lib", "hsa")


def load_metal(install: Optional[MacrdnaInstall] = None) -> ctypes.CDLL:
    return _load_library(install, "metal_lib", "metal")


def main(argv: Optional[List[str]] = None) -> int:
    args = sys.argv[1:] if argv is None else argv
    as_json = "--json" in args
    if any(a not in ("--json", "-h", "--help") for a in args):
        print("usage: macrdna_discover.py [--json]", file=sys.stderr)
        return 2
    if "-h" in args or "--help" in args:
        print("usage: macrdna_discover.py [--json]")
        return 0

    inst = discover()
    if inst is None:
        if as_json:
            print(json.dumps({"found": False}))
        else:
            print("macrdna installation not found", file=sys.stderr)
        return 1

    online = is_daemon_online(inst.socket_path)
    if as_json:
        payload = inst.to_dict()
        payload["found"] = True
        payload["daemon_online"] = online
        print(json.dumps(payload, indent=2))
    else:
        print(f"prefix:        {inst.prefix} ({inst.source})")
        if inst.version:
            print(f"version:       {inst.version}")
        print(
            f"socket:        {inst.socket_path} ({'online' if online else 'offline'})"
        )
        if inst.vk_icd:
            print(f"vk_icd:        {inst.vk_icd}")
        if inst.rocm_path:
            print(f"rocm_path:     {inst.rocm_path}")
        if inst.metal_lib:
            print(f"metal_lib:     {inst.metal_lib}")
        if inst.vulkan_lib:
            print(f"vulkan_lib:    {inst.vulkan_lib}")
        if inst.hip_lib:
            print(f"hip_lib:       {inst.hip_lib}")
        if inst.hsa_lib:
            print(f"hsa_lib:       {inst.hsa_lib}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
