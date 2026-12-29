#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Self-contained open-source toolchain bootstrap, CLT-only XNU SDK shim, and p17 firmware extractor
for zero-PC on-device OTA on OPPO Pad Mini (OPD2515).

Design principles:
  - Python 3.9+ compatible (so macOS stock /usr/bin/python3 can run `check` and `init` before
    Python 3.12 is bootstrapped).
  - 100% open-source upstream archives pinned by exact SHA-256 (ZERO Apple/Qualcomm binaries).
  - Self-contained under `<workspace>/toolchain/` (zero Homebrew or 20 GB full Xcode required;
    reuses valid system/Homebrew binaries when present).
  - Extracts the device's own 5 build-time firmwares from its own p17 `kernel-stable.macho`
    only when they strictly match `gpu-firmware.pins` and `wifi-bdf.pins` (sha256 + size).
  - Injects `safe.directory=*` via `GIT_CONFIG_COUNT` so root daemon (`opd-updaterd`) vs user
    (`macos`) directory ownership never triggers Git exit 128 (`dubious ownership`).
"""
from __future__ import annotations

import hashlib
import http.client
import os
import plistlib
import re
import shlex
import shutil
import signal
import socket
import ssl
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
import zipfile
from pathlib import Path
from typing import Any, Callable

# Never write root-owned __pycache__/*.pyc inside signed app bundles.
sys.dont_write_bytecode = True

ProgressFn = Callable[[str, str, float], None]

REQUIRED_LLVM_TOOLS = (
    "clang",
    "lld-link",
    "llvm-lib",
    "llvm-rc",
    "llvm-objdump",
    "llvm-objcopy",
    "llvm-as",
    "llvm-nm",
)

# Pinned 100% open-source upstream archives for macOS ARM64 (exact SHA-256 verified before extraction).
PINNED_TOOLS: dict[str, dict[str, Any]] = {
    "zstd": {
        "urls": [
            "https://github.com/facebook/zstd/releases/download/v1.6.0/zstd-1.6.0.tar.gz",
        ],
        "sha256": "2ba599ae2a257976278e7e71e998433a387bfd18aa7b78678229fd5d84f5e9b8",
        "filename": "zstd-1.6.0.tar.gz",
    },
    "python312": {
        "urls": [
            "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/"
            "cpython-3.12.16+20261215-aarch64-apple-darwin-install_only.tar.gz",
        ],
        "sha256": "8f49cf65aeaf5f9e412ba809c8fd298bdd062e51995dcbe68fc566d70495ead4",
        "filename": "cpython-3.12.16-aarch64-apple-darwin.tar.gz",
    },
    "llvm23": {
        "urls": [
            "https://github.com/llvm/llvm-project/releases/download/llvmorg-23.1.5/"
            "LLVM-23.1.5-macOS-ARM64.tar.zst",
        ],
        "sha256": "503de30ef90311e0b143623801b19af2250adac6d69faed65ad0051170202e3b",
        "filename": "LLVM-23.1.5-macOS-ARM64.tar.zst",
        "size": 870744771,
    },
    "cmake": {
        "urls": [
            "https://github.com/Kitware/CMake/releases/download/v4.5.2/"
            "cmake-4.5.2-macos-universal.tar.gz",
        ],
        "sha256": "55d0cc30ab949dfa074a84cce5b90b45554ed035e032cd6470bc8dae09e86778",
        "filename": "cmake-4.5.2-macos-universal.tar.gz",
    },
    "ninja": {
        "urls": [
            "https://github.com/ninja-build/ninja/releases/download/v1.13.2/ninja-mac.zip",
        ],
        "sha256": "c99048673aa765960a99cf10c6ddb9f1fad506099ff0a0e137ad8960a88f321b",
        "filename": "ninja-mac.zip",
    },
    "dtc": {
        "urls": [
            "https://github.com/dgibson/dtc/archive/refs/tags/v1.7.2.tar.gz",
        ],
        "sha256": "8f1486962f093f28a2f79f01c1fd82f144ef640ceabe555536d43362212ceb7c",
        "filename": "dtc-1.7.2.tar.gz",
    },
    "mtools": {
        "urls": [
            "https://ftpmirror.gnu.org/gnu/mtools/mtools-4.0.48.tar.gz",
            "https://mirrors.kernel.org/gnu/mtools/mtools-4.0.48.tar.gz",
            "https://ftp.gnu.org/gnu/mtools/mtools-4.0.48.tar.gz",
        ],
        "sha256": "88f273c6629ad5464482e98a9980727f585eead8736c50717c95e36f05ca05dc",
        "filename": "mtools-4.0.48.tar.gz",
    },
    "iig-port": {
        "urls": [
            "https://github.com/Nyktis/iig-port/archive/ea6d147d668ca15d490da638012243fcd705f30d.tar.gz",
        ],
        "sha256": "e5c8726cfcf35208e63823f15ea8662b313873356c09a5a32fe0870c911989d3",
        "filename": "iig-port-ea6d147.tar.gz",
    },
    "glslang": {
        "urls": [
            "https://github.com/KhronosGroup/glslang/releases/download/16.7.0/"
            "glslang-16.7.0-macos-universal-release.tar.gz",
        ],
        "sha256": "acda3719606175cb4617ef6b510ddf5048d46b9106c7c4482c377b176cb43972",
        "filename": "glslang-16.7.0-macos-universal-release.tar.gz",
    },
    "bison": {
        "urls": [
            "https://ftpmirror.gnu.org/gnu/bison/bison-3.8.2.tar.gz",
            "https://mirrors.kernel.org/gnu/bison/bison-3.8.2.tar.gz",
            "https://ftp.gnu.org/gnu/bison/bison-3.8.2.tar.gz",
        ],
        "sha256": "06c9e13bdf7eb24d4ceb6b59205a4f67c2c7e7213119644430fe82fbd14a0abb",
        "filename": "bison-3.8.2.tar.gz",
    },
    "rustup-init": {
        "urls": [
            "https://static.rust-lang.org/rustup/archive/1.29.0/aarch64-apple-darwin/rustup-init",
        ],
        "sha256": "aeb4105778ca1bd3c6b0e75768f581c656633cd51368fa61289b6a71696ac7e1",
        "filename": "rustup-init-1.29.0",
    },
}

# Known file header prefixes for fast, pin-verified extraction of the user's own
# build-time firmwares from their own p17 `kernel-stable.macho`.
FIRMWARE_MAGICS: dict[str, bytes] = {
    "gen80900_gmu.bin": bytes.fromhex("000000000000000002000000"),
    "gen80900_sqe.fw": bytes.fromhex("000000009500310194770001"),
    "gen80900_zap.mbn": bytes.fromhex("7f454c460101010000000000"),
    "bdwlan.elf": bytes.fromhex("7f454c460101016100000000"),
    "regdb.bin": bytes.fromhex("14ba1400"),
}

# Alternate known header prefixes for newer ColorOS releases (kept separate so
# FIRMWARE_MAGICS stays dict[str, bytes] for existing callers/tests).
FIRMWARE_ALT_MAGICS: dict[str, tuple[bytes, ...]] = {
    # ColorOS OPD2515_17.0.0.104(CN01) gen80900_sqe.fw (124,948 B)
    "gen80900_sqe.fw": (bytes.fromhex("0000000007013101047a0001"),),
}

FALLBACK_TARGET_CONDITIONALS_H = """\
#ifndef __TARGETCONDITIONALS__
#define __TARGETCONDITIONALS__
#if !defined(__is_target_os)
#error "TargetConditionals.h stand-in needs clang's __is_target_os"
#endif
#ifndef TARGET_OS_MAC
#define TARGET_OS_MAC          1
#endif
#ifndef TARGET_OS_OSX
#define TARGET_OS_OSX          (__is_target_os(macos))
#endif
#ifndef TARGET_OS_IOS
#define TARGET_OS_IOS          (__is_target_os(ios) && !__is_target_environment(macabi))
#endif
#ifndef TARGET_OS_TV
#define TARGET_OS_TV           (__is_target_os(tvos))
#endif
#ifndef TARGET_OS_WATCH
#define TARGET_OS_WATCH        (__is_target_os(watchos))
#endif
#ifndef TARGET_OS_VISION
#define TARGET_OS_VISION       (__is_target_os(xros))
#endif
#ifndef TARGET_OS_BRIDGE
#define TARGET_OS_BRIDGE       0
#endif
#ifndef TARGET_OS_DRIVERKIT
#define TARGET_OS_DRIVERKIT    (__is_target_os(driverkit))
#endif
#ifndef TARGET_OS_MACCATALYST
#define TARGET_OS_MACCATALYST  (__is_target_environment(macabi))
#endif
#ifndef TARGET_OS_UIKITFORMAC
#define TARGET_OS_UIKITFORMAC  TARGET_OS_MACCATALYST
#endif
#ifndef TARGET_OS_IPHONE
#define TARGET_OS_IPHONE       (TARGET_OS_IOS || TARGET_OS_TV || TARGET_OS_WATCH || TARGET_OS_VISION || TARGET_OS_BRIDGE || TARGET_OS_MACCATALYST)
#endif
#ifndef TARGET_OS_SIMULATOR
#define TARGET_OS_SIMULATOR    (__is_target_environment(simulator))
#endif
#ifndef TARGET_OS_EMBEDDED
#define TARGET_OS_EMBEDDED     (TARGET_OS_IPHONE && !TARGET_OS_SIMULATOR && !TARGET_OS_MACCATALYST)
#endif
#ifndef TARGET_IPHONE_SIMULATOR
#define TARGET_IPHONE_SIMULATOR TARGET_OS_SIMULATOR
#endif
#ifndef TARGET_OS_NANO
#define TARGET_OS_NANO         TARGET_OS_WATCH
#endif
#ifndef TARGET_OS_LINUX
#define TARGET_OS_LINUX        0
#endif
#ifndef TARGET_OS_WINDOWS
#define TARGET_OS_WINDOWS      0
#endif
#ifndef TARGET_OS_WIN32
#define TARGET_OS_WIN32        0
#endif
#ifndef TARGET_OS_UNIX
#define TARGET_OS_UNIX         0
#endif
#ifndef TARGET_OS_EXCLAVECORE
#define TARGET_OS_EXCLAVECORE  0
#endif
#ifndef TARGET_OS_EXCLAVEKIT
#define TARGET_OS_EXCLAVEKIT   0
#endif
#if defined(__arm64__) || defined(__aarch64__)
#ifndef TARGET_CPU_ARM64
#define TARGET_CPU_ARM64       1
#endif
#else
#ifndef TARGET_CPU_ARM64
#define TARGET_CPU_ARM64       0
#endif
#endif
#if defined(__arm__) && !TARGET_CPU_ARM64
#ifndef TARGET_CPU_ARM
#define TARGET_CPU_ARM         1
#endif
#else
#ifndef TARGET_CPU_ARM
#define TARGET_CPU_ARM         0
#endif
#endif
#if defined(__x86_64__)
#ifndef TARGET_CPU_X86_64
#define TARGET_CPU_X86_64      1
#endif
#else
#ifndef TARGET_CPU_X86_64
#define TARGET_CPU_X86_64      0
#endif
#endif
#if defined(__i386__)
#ifndef TARGET_CPU_X86
#define TARGET_CPU_X86         1
#endif
#else
#ifndef TARGET_CPU_X86
#define TARGET_CPU_X86         0
#endif
#endif
#ifndef TARGET_CPU_PPC
#define TARGET_CPU_PPC         0
#endif
#ifndef TARGET_CPU_PPC64
#define TARGET_CPU_PPC64       0
#endif
#ifndef TARGET_CPU_68K
#define TARGET_CPU_68K         0
#endif
#ifndef TARGET_CPU_ALPHA
#define TARGET_CPU_ALPHA       0
#endif
#ifndef TARGET_CPU_MIPS
#define TARGET_CPU_MIPS        0
#endif
#ifndef TARGET_CPU_SPARC
#define TARGET_CPU_SPARC       0
#endif
#ifndef TARGET_RT_LITTLE_ENDIAN
#define TARGET_RT_LITTLE_ENDIAN (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
#endif
#ifndef TARGET_RT_BIG_ENDIAN
#define TARGET_RT_BIG_ENDIAN    (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
#endif
#ifndef TARGET_RT_64_BIT
#define TARGET_RT_64_BIT        (__LP64__)
#endif
#ifndef TARGET_RT_MAC_CFM
#define TARGET_RT_MAC_CFM       0
#endif
#ifndef TARGET_RT_MAC_MACHO
#define TARGET_RT_MAC_MACHO     1
#endif
#ifndef TARGET_ABI_USES_IOS_VALUES
#define TARGET_ABI_USES_IOS_VALUES (!TARGET_CPU_X86_64 || (TARGET_OS_IPHONE && !TARGET_OS_MACCATALYST))
#endif
#endif /* __TARGETCONDITIONALS__ */
"""

# Minimal xcodebuild shim used ONLY on CLT-only macOS tablets (no full 20 GB Xcode) to build
# UniXNU's single-file `libfirehose_kernel.a` exactly like `scripts/build-firehose.sh` on Linux.
CLT_XCODEBUILD_SHIM = """\
#!/usr/bin/env python3
import os
import subprocess
import sys
from pathlib import Path

args = sys.argv[1:]
if "-version" in args:
    print("Xcode 27.3 (OPD2515 CLT Shim)")
    print("Build version 27C000")
    sys.exit(0)

# Parse key=value and -flag value arguments passed by UniXNU scripts/build-firehose.sh
kv = {}
target = ""
i = 0
while i < len(args):
    a = args[i]
    if a == "-target" and i + 1 < len(args):
        target = args[i + 1]
        i += 2
        continue
    if "=" in a and not a.startswith("-"):
        k, v = a.split("=", 1)
        kv[k] = v
    i += 1

if target != "libfirehose_kernel":
    sys.stderr.write(f"xcodebuild CLT shim: unsupported target {target!r}; full Xcode required\\n")
    sys.exit(1)

fakeroot = Path(kv.get("FAKEROOT_DIR") or kv.get("DSTROOT") or ".cache/fakeroot").resolve()
arch = (kv.get("ARCHS") or "arm64").split()[0]
ios_ver = kv.get("IPHONEOS_DEPLOYMENT_TARGET", "17.0")
work = Path(".cache/libdispatch-work").resolve()
obj_dir = Path(kv.get("OBJROOT", "build/firehose/obj")).resolve()
obj_dir.mkdir(parents=True, exist_ok=True)
(fakeroot / "usr/local/lib/kernel").mkdir(parents=True, exist_ok=True)
(fakeroot / "usr/local/include/kernel/os").mkdir(parents=True, exist_ok=True)

obj = obj_dir / "firehose_buffer.o"
lib = fakeroot / "usr/local/lib/kernel/libfirehose_kernel.a"
sdk_root_s = os.environ.get("UNIXNU_KERNEL_SDK", "").strip()
if sdk_root_s:
    sdk_root = Path(sdk_root_s).resolve()
else:
    sdk_root = (Path(__file__).resolve().parents[2] / "clt-xnu-sdk").resolve()
tools_dir = os.environ.get("UNIXNU_KERNEL_TOOLS", "").strip()
clang_bin = str(Path(tools_dir) / "clang") if tools_dir and (Path(tools_dir) / "clang").is_file() else "/Library/Developer/CommandLineTools/usr/bin/clang"
subprocess.run([
    clang_bin,
    "-target", f"{arch}-apple-ios{ios_ver}",
    "-std=gnu11", "-Os", "-g", "-mkernel", "-nostdinc", "-Wno-packed",
    "-DKERNEL=1", "-DDISPATCH_USE_DTRACE=0",
    "-DOS_ATOMIC_CONFIG_MEMORY_ORDER_DEPENDENCY=1",
    "-DOS_ATOMIC_CONFIG_STARVATION_FREE_ONLY=0",
    f"-I{work}",
    f"-I{fakeroot / 'System/Library/Frameworks/Kernel.framework/PrivateHeaders'}",
    f"-I{fakeroot / 'System/Library/Frameworks/Kernel.framework/Headers'}",
    f"-I{fakeroot / 'usr/local/include/os'}",
    f"-I{fakeroot / 'usr/local/include/firehose'}",
    f"-I{fakeroot / 'usr/include'}",
    f"-I{sdk_root / 'usr/include'}",
    f"-I{fakeroot / 'usr/local/include'}",
    f"-I{work.parent / 'xnu-work/EXTERNAL_HEADERS'}",
    "-c", str(work / "src/firehose/firehose_buffer.c"),
    "-o", str(obj),
], check=True)
if lib.exists():
    lib.unlink()
subprocess.run(["/usr/bin/libtool", "-static", "-o", str(lib), str(obj)], check=True)
hdr_out = fakeroot / "usr/local/include/kernel/os/firehose_buffer_private.h"
r = subprocess.run([
    "unifdef", "-DKERNEL=1", "-DOS_FIREHOSE_SPI=1",
    "-DOS_VOUCHER_ACTIVITY_SPI_TYPES=1", "-UOS_VOUCHER_ACTIVITY_SPI",
    "-o", str(hdr_out), str(work / "os/firehose_buffer_private.h"),
])
if r.returncode not in (0, 1):
    sys.exit(r.returncode)
"""

# Minimal glslc wrapper backed by Khronos glslangValidator (used only if real shaderc glslc is absent).
GLSLC_SHIM = """\
#!/usr/bin/env python3
import os
import subprocess
import sys

args = sys.argv[1:]
target_env = "vulkan1.1"
out_path = None
src_path = None
i = 0
while i < len(args):
    a = args[i]
    if a.startswith("--target-env="):
        target_env = a.split("=", 1)[1]
    elif a == "--target-env" and i + 1 < len(args):
        target_env = args[i + 1]
        i += 1
    elif a == "-o" and i + 1 < len(args):
        out_path = args[i + 1]
        i += 1
    elif a.startswith("-O") or a == "-g":
        pass
    elif not a.startswith("-"):
        src_path = a
    i += 1

if not src_path or not out_path:
    sys.stderr.write("glslc shim: expected source and -o output\\n")
    sys.exit(2)

validator = os.path.join(os.path.dirname(os.path.abspath(__file__)), "glslangValidator")
if not os.path.isfile(validator):
    validator = "glslangValidator"
cmd = [validator, "-V", "--target-env", target_env, "-o", out_path, src_path]
raise SystemExit(subprocess.run(cmd).returncode)
"""

# Minimal SPIR-V structural validator fallback used only when real spirv-val is absent
# (glslangValidator already performs semantic validation when compiling the smoke shaders).
SPIRV_VAL_SHIM = """\
#!/usr/bin/env python3
import struct
import sys
from pathlib import Path

args = [a for a in sys.argv[1:] if not a.startswith("-")]
# Skip value of --target-env <val>
filtered = []
i = 0
raw = sys.argv[1:]
while i < len(raw):
    if raw[i] == "--target-env" and i + 1 < len(raw):
        i += 2
        continue
    if not raw[i].startswith("-"):
        filtered.append(raw[i])
    i += 1

if not filtered:
    sys.exit(0)
data = Path(filtered[-1]).read_bytes()
if len(data) < 20 or len(data) % 4 != 0:
    sys.stderr.write("spirv-val shim: invalid SPIR-V size\\n")
    sys.exit(1)
magic, version, _gen, bound, schema = struct.unpack_from("<5I", data, 0)
if magic != 0x07230203 or bound == 0 or schema != 0:
    sys.stderr.write(f"spirv-val shim: invalid SPIR-V header magic={hex(magic)}\\n")
    sys.exit(1)
sys.exit(0)
"""


def _proxy_is_reachable(proxy_url: str) -> bool:
    """Return False if proxy_url targets a localhost port that is refusing connections."""
    try:
        parsed = urllib.parse.urlparse(proxy_url if "://" in proxy_url else f"http://{proxy_url}")
        host = (parsed.hostname or "").lower()
        port = parsed.port
    except ValueError:
        return False
    if host in ("127.0.0.1", "localhost", "::1") and port:
        try:
            with socket.create_connection((host, port), timeout=0.5):
                return True
        except OSError:
            return False
    return True


def propagate_system_proxy(env: dict[str, str]) -> dict[str, str]:
    """Propagate an active macOS system proxy (scutil --proxy) into env for git/curl/cargo/rustup.

    LaunchDaemons and sudo shells do not inherit HTTP_PROXY/HTTPS_PROXY, so git/cargo/curl
    would otherwise bypass the user's active macOS system proxy. Dead localhost proxies are
    skipped so we never break direct connections when a proxy app is stopped.
    """
    proxies = urllib.request.getproxies()
    https_p = proxies.get("https") or proxies.get("http")
    http_p = proxies.get("http") or proxies.get("https")
    if https_p and not any(k in env for k in ("https_proxy", "HTTPS_PROXY")):
        if _proxy_is_reachable(https_p):
            env["https_proxy"] = https_p
            env["HTTPS_PROXY"] = https_p
    if http_p and not any(k in env for k in ("http_proxy", "HTTP_PROXY")):
        if _proxy_is_reachable(http_p):
            env["http_proxy"] = http_p
            env["HTTP_PROXY"] = http_p
    if proxies.get("no") and not any(k in env for k in ("no_proxy", "NO_PROXY")):
        env["no_proxy"] = proxies["no"]
        env["NO_PROXY"] = proxies["no"]
    return env


def git_safe_env(base_env: dict[str, str] | None = None) -> dict[str, str]:
    """Return a copy of env with `safe.directory=*`, active macOS proxy propagation, and resilient HTTP/1.1 git defaults."""
    env = dict(os.environ if base_env is None else base_env)
    propagate_system_proxy(env)
    try:
        count = max(0, int(env.get("GIT_CONFIG_COUNT", "0") or "0"))
    except ValueError:
        count = 0
    existing_keys: dict[str, set[str]] = {}
    for idx in range(count):
        k = env.get(f"GIT_CONFIG_KEY_{idx}", "").lower()
        v = env.get(f"GIT_CONFIG_VALUE_{idx}", "")
        if k:
            existing_keys.setdefault(k, set()).add(v)
    desired = (
        ("safe.directory", "*"),
        ("http.version", "HTTP/1.1"),
        ("http.postBuffer", "524288000"),
    )
    for key, val in desired:
        if key == "safe.directory":
            if val in existing_keys.get(key, set()):
                continue
        elif key.lower() in existing_keys:
            continue
        env[f"GIT_CONFIG_KEY_{count}"] = key
        env[f"GIT_CONFIG_VALUE_{count}"] = val
        count += 1
    env["GIT_CONFIG_COUNT"] = str(count)
    return env


def run_git_resilient(
    cmd: list[str],
    *,
    env: dict[str, str] | None = None,
    cwd: str | None = None,
    retries: int = 3,
    cleanup_dir: Path | None = None,
) -> None:
    """Run a git network command with automatic retry and HTTP/1.1 fallback.

    Eliminates transient `curl 92 HTTP/2 stream CANCEL` / early EOF drops common behind
    local proxies or Wi-Fi links during large clones/fetches.
    """
    safe_env = git_safe_env(env)
    safe_env.setdefault("GIT_TERMINAL_PROMPT", "0")
    last_exc: Exception | None = None
    for attempt in range(1, max(1, retries) + 1):
        if cleanup_dir is not None and cleanup_dir.exists():
            shutil.rmtree(cleanup_dir, ignore_errors=True)
        run_cmd = list(cmd)
        if run_cmd and run_cmd[0] == "git":
            extra = [
                "-c", "http.lowSpeedLimit=1000",
                "-c", "http.lowSpeedTime=60",
                "-c", "http.postBuffer=524288000",
            ]
            if attempt >= 2:
                extra.extend(["-c", "http.version=HTTP/1.1"])
            run_cmd = [run_cmd[0], *extra, *run_cmd[1:]]
        try:
            subprocess.run(run_cmd, env=safe_env, cwd=cwd, check=True)
            return
        except subprocess.CalledProcessError as exc:
            last_exc = exc
            if attempt < retries:
                time.sleep(min(6, 2 * attempt))
    assert last_exc is not None
    raise last_exc


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _detect_dead_localhost_proxy() -> str | None:
    """Return 'host:port' if system/env proxy points at a localhost port refusing TCP connections."""
    proxies = urllib.request.getproxies()
    seen: set[tuple[str, int]] = set()
    for scheme, val in proxies.items():
        if not val or scheme.lower() == "no":
            continue
        try:
            parsed = urllib.parse.urlparse(val if "://" in val else f"http://{val}")
            host = (parsed.hostname or "").lower()
            port = parsed.port
        except ValueError:
            continue
        if host in ("127.0.0.1", "localhost", "::1") and port and (host, port) not in seen:
            seen.add((host, port))
            try:
                with socket.create_connection((host, port), timeout=1.0):
                    pass
            except OSError:
                return f"{host}:{port}"
    return None


class _TruncatedDownload(OSError):
    """Raised when an HTTP response terminates before reaching Content-Length."""


def _ssl_context() -> ssl.SSLContext:
    ctx = ssl.create_default_context()
    # OpenSSL 3.x (used by python-build-standalone 3.12) rejects clean-close-without-close_notify
    # from some CDNs/proxies unless OP_IGNORE_UNEXPECTED_EOF is enabled.
    ctx.options |= getattr(ssl, "OP_IGNORE_UNEXPECTED_EOF", 0)
    return ctx


def _curl_proxy_env() -> dict[str, str]:
    """Propagate active macOS scutil/system proxies to /usr/bin/curl when env proxy vars are unset."""
    return propagate_system_proxy(dict(os.environ))


def _probe_content_length_curl(url: str, env: dict[str, str]) -> int:
    try:
        out = subprocess.check_output(
            [
                "/usr/bin/curl", "-fsSLI", "--connect-timeout", "15", "--max-time", "20",
                "-A", "OPD2515-Updater/2.2", url,
            ],
            env=env,
            stderr=subprocess.DEVNULL,
            text=True,
            timeout=25,
        )
        # Take the final Content-Length header (after any 302 redirect)
        cl = 0
        for line in out.splitlines():
            if line.lower().startswith("content-length:"):
                val = line.split(":", 1)[1].strip()
                if val.isdecimal() and int(val) > 0:
                    cl = int(val)
        return cl
    except Exception:
        return 0


def _download_with_curl(
    url: str,
    part: Path,
    expected: str,
    *,
    label: str,
    progress: ProgressFn | None,
    stage: str,
    frac_start: float,
    frac_end: float,
    expected_size: int = 0,
) -> tuple[bool, str]:
    """Download url into part using native macOS /usr/bin/curl with HTTP Range resume (-C -)."""
    env = _curl_proxy_env()
    total = expected_size if expected_size > 0 else (_probe_content_length_curl(url, env) if progress else 0)
    consecutive_stalls = 0
    force_http1 = False
    last_err = ""
    for _seg in range(30):
        before_sz = part.stat().st_size if part.is_file() else 0
        cmd = [
            "/usr/bin/curl", "-fL", "-sS",
            "--connect-timeout", "25",
            "--speed-limit", "4096",
            "--speed-time", "45",
            "-A", "OPD2515-Updater/2.2",
        ]
        if force_http1:
            cmd.append("--http1.1")
        if before_sz > 0:
            cmd.extend(["-C", "-"])
        cmd.extend(["-o", str(part), url])

        proc = subprocess.Popen(cmd, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        last_reported = -1
        try:
            while proc.poll() is None:
                time.sleep(1.5)
                if progress and part.is_file():
                    cur = part.stat().st_size
                    if cur != last_reported:
                        last_reported = cur
                        mb_done = cur / (1024 * 1024)
                        if total > 0:
                            frac = frac_start + (frac_end - frac_start) * min(1.0, cur / total)
                            mb_tot = total / (1024 * 1024)
                            progress(stage, f"下载 {label}（{mb_done:.1f}/{mb_tot:.1f} MiB）…", frac)
                        else:
                            progress(stage, f"下载 {label}（{mb_done:.1f} MiB）…", frac_start)
            stderr_txt = (proc.stderr.read() if proc.stderr else "").strip()
        except BaseException:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
            raise
        finally:
            if proc.stderr:
                proc.stderr.close()
        if proc.returncode == 0:
            if progress and total > 0:
                mb_tot = total / (1024 * 1024)
                progress(stage, f"下载 {label}（{mb_tot:.1f}/{mb_tot:.1f} MiB）…", frac_end)
            return True, ""

        last_err = f"curl exit {proc.returncode}: {stderr_txt}"
        # Only discard .part on actual range errors (exit 33 CURLE_RANGE_ERROR or exit 22 HTTP 416).
        # Transient HTTP 429/502/503/504 (exit 22 without 416) preserve .part and back off normally.
        if before_sz > 0 and part.is_file() and (
            proc.returncode == 33 or (proc.returncode == 22 and "416" in stderr_txt)
        ):
            if _sha256_file(part).lower() == expected:
                return True, ""
            part.unlink(missing_ok=True)
            consecutive_stalls += 1
            if consecutive_stalls >= 6:
                break
            time.sleep(min(8, 1 + consecutive_stalls))
            continue
        if proc.returncode in (18, 56, 92):
            force_http1 = True
        after_sz = part.stat().st_size if part.is_file() else 0
        if after_sz - before_sz >= 256 * 1024:
            consecutive_stalls = 0
        else:
            consecutive_stalls += 1
        if consecutive_stalls >= 6:
            break
        time.sleep(min(8, 1 + consecutive_stalls))
    return False, last_err


def download_verified(
    urls: list[str],
    dst: Path,
    expected_sha256: str,
    *,
    label: str = "",
    progress: ProgressFn | None = None,
    stage: str = "init_builder",
    frac_start: float = 0.0,
    frac_end: float = 1.0,
    use_curl: bool | None = None,
    expected_size: int = 0,
) -> Path:
    """Download from pinned URL(s) into dst with HTTP Range resume and exact SHA-256 verification.

    Prefers native macOS `/usr/bin/curl` (HTTP/2 + LibreSSL + `-C -` Range resume) when available,
    falling back to `urllib` with Range resume and OpenSSL `OP_IGNORE_UNEXPECTED_EOF`.
    """
    expected = expected_sha256.lower()
    if dst.is_file() and _sha256_file(dst).lower() == expected:
        return dst
    dst.parent.mkdir(parents=True, exist_ok=True)
    part = dst.with_name(f".{dst.name}.part")
    if part.is_file() and _sha256_file(part).lower() == expected:
        os.replace(part, dst)
        return dst

    should_use_curl = os.path.isfile("/usr/bin/curl") if use_curl is None else use_curl
    ssl_ctx = _ssl_context()
    last_err: Exception | str | None = None
    for url in urls:
        if should_use_curl:
            # If a pre-existing .part resumes to a SHA-256 mismatch, retry once fresh from byte 0.
            for fresh_try in range(2):
                had_part = part.is_file() and part.stat().st_size > 0
                ok, curl_err = _download_with_curl(
                    url,
                    part,
                    expected,
                    label=label or dst.name,
                    progress=progress,
                    stage=stage,
                    frac_start=frac_start,
                    frac_end=frac_end,
                    expected_size=expected_size,
                )
                if ok:
                    got = _sha256_file(part).lower()
                    if got != expected:
                        part.unlink(missing_ok=True)
                        last_err = f"SHA-256 mismatch for {url}: got {got}, expected {expected}"
                        if had_part and fresh_try == 0:
                            continue
                        break
                    os.replace(part, dst)
                    return dst
                last_err = curl_err
                break
            # Clear partial bytes before trying the next mirror so mirror N+1 never resumes on top of mirror N errors.
            if len(urls) > 1:
                part.unlink(missing_ok=True)
            continue

        consecutive_stalls = 0
        max_segments = 30
        retried_fresh_sha = False
        for _seg in range(max_segments):
            existing = part.stat().st_size if part.is_file() else 0
            headers = {"User-Agent": "OPD2515-Updater/2.2", "Accept-Encoding": "identity"}
            if existing > 0:
                headers["Range"] = f"bytes={existing}-"
            bytes_this_seg = 0
            try:
                req = urllib.request.Request(url, headers=headers)
                with urllib.request.urlopen(req, timeout=90, context=ssl_ctx) as resp:
                    status = getattr(resp, "status", 200)
                    cl_hdr = resp.headers.get("Content-Length")
                    seg_len = int(cl_hdr) if (cl_hdr and cl_hdr.strip().isdecimal()) else 0
                    total = 0
                    mode = "wb"
                    done = 0

                    if existing > 0 and status == 206:
                        cr = resp.headers.get("Content-Range", "").strip()
                        m = re.fullmatch(r"bytes (\d+)-(\d+)/(\d+|\*)", cr, re.IGNORECASE)
                        if m and int(m.group(1)) == existing:
                            mode = "ab"
                            done = existing
                            if m.group(3) != "*":
                                total = int(m.group(3))
                            elif seg_len > 0:
                                total = existing + seg_len
                        else:
                            # Server returned unexpected range; discard stale .part and issue a clean Range-less request.
                            part.unlink(missing_ok=True)
                            consecutive_stalls += 1
                            if consecutive_stalls >= 6:
                                last_err = RuntimeError(f"Unexpected Content-Range {cr!r} for {url}")
                                break
                            continue
                    else:
                        existing = 0
                        total = seg_len

                    last_pct = -1
                    last_emit = 0.0
                    with part.open(mode) as out_f:
                        while True:
                            chunk = resp.read(256 * 1024)
                            if not chunk:
                                break
                            out_f.write(chunk)
                            done += len(chunk)
                            bytes_this_seg += len(chunk)
                            if progress and total > 0:
                                now = time.monotonic()
                                pct = int(done * 100 / total)
                                if pct >= last_pct + 1 or (now - last_emit) >= 2.0 or pct == 100:
                                    last_pct = pct
                                    last_emit = now
                                    frac = frac_start + (frac_end - frac_start) * min(1.0, done / total)
                                    mb_done = done / (1024 * 1024)
                                    mb_tot = total / (1024 * 1024)
                                    progress(stage, f"下载 {label or dst.name}（{mb_done:.1f}/{mb_tot:.1f} MiB）…", frac)

                if seg_len > 0 and bytes_this_seg < seg_len:
                    raise _TruncatedDownload(
                        f"truncated HTTP stream for {url}: received {done}/{total or (existing + seg_len)} bytes"
                    )
                if total > 0 and done < total:
                    raise _TruncatedDownload(f"incomplete file for {url}: {done}/{total} bytes")

                got = _sha256_file(part).lower()
                if got != expected:
                    part.unlink(missing_ok=True)
                    if existing > 0 and not retried_fresh_sha:
                        retried_fresh_sha = True
                        continue
                    raise RuntimeError(f"SHA-256 mismatch for {url}: got {got}, expected {expected}")
                os.replace(part, dst)
                return dst
            except urllib.error.HTTPError as exc:
                if exc.code == 416 and part.is_file():
                    if _sha256_file(part).lower() == expected:
                        os.replace(part, dst)
                        return dst
                    part.unlink(missing_ok=True)
                    continue
                last_err = exc
                consecutive_stalls += 1
                if consecutive_stalls >= 6:
                    break
                time.sleep(min(8, 2 * consecutive_stalls))
            except (_TruncatedDownload, urllib.error.URLError, http.client.HTTPException, OSError, TimeoutError) as exc:
                last_err = exc
                if bytes_this_seg >= 256 * 1024:
                    consecutive_stalls = 0
                else:
                    consecutive_stalls += 1
                if consecutive_stalls >= 6:
                    break
                time.sleep(min(8, 1 + consecutive_stalls))
            except Exception as exc:
                last_err = exc
                break
        if len(urls) > 1:
            part.unlink(missing_ok=True)
    dead_proxy = _detect_dead_localhost_proxy()
    if dead_proxy:
        raise RuntimeError(
            f"下载 {label or dst.name} 失败：检测到系统代理 {dead_proxy} 未运行（拒绝连接），"
            f"请关闭系统代理或启动代理软件后重试。原始错误：{last_err}"
        )
    raise RuntimeError(f"下载 {label or dst.name} 失败：{last_err}")


def _python_version_tuple(py_path: Path) -> tuple[int, int] | None:
    if not py_path.is_file() or not os.access(py_path, os.X_OK):
        return None
    try:
        out = subprocess.check_output(
            [str(py_path), "-c", "import sys; print(f'{sys.version_info[0]}.{sys.version_info[1]}')"],
            stderr=subprocess.DEVNULL,
            text=True,
            timeout=5,
        ).strip()
        parts = out.split(".")
        return (int(parts[0]), int(parts[1]))
    except Exception:
        return None


def discover_python311(workspace: Path) -> Path | None:
    """Locate a Python >= 3.11 interpreter (required by UniXNU `import tomllib`)."""
    cands: list[Path] = []
    env_py = os.environ.get("OPD_PYTHON311_BIN", "").strip()
    if env_py:
        cands.append(Path(env_py))
    cands.extend([
        workspace / "toolchain" / "python" / "bin" / "python3",
        workspace / "work" / "toolchain" / "python" / "bin" / "python3",
        Path("/opt/homebrew/opt/python@3.12/libexec/bin/python3"),
        Path("/opt/homebrew/opt/python@3.12/bin/python3.12"),
        Path("/opt/homebrew/opt/python@3.13/libexec/bin/python3"),
        Path("/opt/homebrew/opt/python@3.13/bin/python3.13"),
        Path("/opt/homebrew/opt/python@3.11/libexec/bin/python3"),
        Path("/opt/homebrew/opt/python@3.11/bin/python3.11"),
        Path("/opt/homebrew/bin/python3.12"),
        Path("/opt/homebrew/bin/python3.13"),
        Path("/opt/homebrew/bin/python3.11"),
        Path("/opt/homebrew/bin/python3"),
        Path("/usr/local/bin/python3.12"),
        Path("/usr/local/bin/python3"),
    ])
    for name in ("python3.12", "python3.13", "python3.14", "python3.11", "python3"):
        found = shutil.which(name)
        if found:
            cands.append(Path(found))
    seen: set[str] = set()
    for p in cands:
        key = str(p)
        if key in seen:
            continue
        seen.add(key)
        ver = _python_version_tuple(p)
        if ver is not None and ver >= (3, 11):
            return p.resolve()
    return None


def discover_llvm_bin(workspace: Path) -> Path | None:
    """Locate an LLVM/LLD toolchain directory suitable for UniXNU kernel & GPU builds."""
    cands: list[Path] = []
    env_bin = os.environ.get("OPD_LLVM_BIN", "").strip() or os.environ.get("CLANG_BIN", "").strip()
    if env_bin:
        cands.append(Path(env_bin))
    for base in (workspace / "toolchain", workspace / "work" / "toolchain"):
        if base.is_dir():
            for d in sorted(base.glob("LLVM-*/bin"), reverse=True):
                cands.append(d)
            if (base / "llvm" / "bin").is_dir():
                cands.append(base / "llvm" / "bin")
            if (base / "bin").is_dir():
                cands.append(base / "bin")
    cands.extend([
        Path("/opt/homebrew/opt/llvm/bin"),
        Path("/usr/local/opt/llvm/bin"),
    ])
    for d in cands:
        if d.is_dir() and all((d / t).is_file() and os.access(d / t, os.X_OK) for t in REQUIRED_LLVM_TOOLS):
            return d.resolve()
    return None


def discover_tool(workspace: Path, name: str, *, min_bison: bool = False) -> Path | None:
    """Locate a CLI build tool across workspace toolchain, Homebrew, and system PATH."""
    cands: list[Path] = [
        workspace / "toolchain" / "bin" / name,
        workspace / "toolchain" / "cmake" / "CMake.app" / "Contents" / "bin" / name,
        workspace / "toolchain" / "glslang" / "bin" / name,
        workspace / "work" / "toolchain" / "bin" / name,
    ]
    if name == "bison":
        cands.extend([
            workspace / "toolchain" / "bison" / "bin" / "bison",
            Path("/opt/homebrew/opt/bison/bin/bison"),
            Path("/usr/local/opt/bison/bin/bison"),
        ])
    cands.extend([
        Path("/opt/homebrew/bin") / name,
        Path("/usr/local/bin") / name,
        Path("/usr/bin") / name,
    ])
    w = shutil.which(name)
    if w:
        cands.append(Path(w))
    for p in cands:
        if not (p.is_file() and os.access(p, os.X_OK)):
            continue
        if min_bison:
            try:
                out = subprocess.check_output([str(p), "--version"], text=True, stderr=subprocess.DEVNULL, timeout=5)
                m = re.search(r"\b(\d+)\.(\d+)", out)
                if not m or (int(m.group(1)), int(m.group(2))) < (3, 7):
                    continue
            except Exception:
                continue
        return p.resolve()
    return None


def has_clt_macos_sdk() -> tuple[bool, str]:
    """Return (ok, sdk_version) for Apple Command Line Tools / Xcode macOS SDK."""
    clt_clang = Path("/Library/Developer/CommandLineTools/usr/bin/clang")
    if not clt_clang.is_file() and not Path("/usr/bin/clang").is_file():
        return False, ""
    try:
        ver = subprocess.check_output(
            ["xcrun", "--sdk", "macosx", "--show-sdk-version"],
            stderr=subprocess.DEVNULL,
            text=True,
            timeout=5,
        ).strip()
        if ver:
            return True, ver
    except Exception:
        pass
    return False, ""


def has_full_xcode_iphoneos() -> bool:
    """Return True if full Xcode with working xcodebuild + iphoneos SDK is active."""
    try:
        r1 = subprocess.run(["xcodebuild", "-version"], capture_output=True, timeout=5, check=False)
        r2 = subprocess.run(
            ["xcrun", "--sdk", "iphoneos", "--show-sdk-path"],
            capture_output=True,
            timeout=5,
            check=False,
        )
        return r1.returncode == 0 and r2.returncode == 0 and bool(r2.stdout.strip())
    except Exception:
        return False


def clt_xnu_shim_paths(workspace: Path) -> dict[str, Path]:
    tc = workspace / "toolchain"
    return {
        "sdk": tc / "clt-xnu-sdk",
        "tools_bin": tc / "clt-xnu" / "bin",
        "tools_lib": tc / "clt-xnu" / "lib",
        "xcodebuild_bin": tc / "clt-shims" / "bin",
    }


def has_clt_xnu_shim(workspace: Path) -> bool:
    p = clt_xnu_shim_paths(workspace)
    req_tools = ("clang", "clang++", "ld", "ld-classic", "migcom", "iig", "iig-bin")
    xb = p["xcodebuild_bin"] / "xcodebuild"
    return (
        (p["sdk"] / "SDKSettings.plist").is_file()
        and (p["sdk"] / "usr" / "include" / "TargetConditionals.h").is_file()
        and (p["sdk"] / "usr" / "include" / "stdio.h").is_file()
        and (p["sdk"] / "usr" / "lib").is_dir()
        and (p["tools_lib"] / "libclang.dylib").is_file()
        and xb.is_file()
        and os.access(xb, os.X_OK)
        and all((p["tools_bin"] / t).is_file() and os.access(p["tools_bin"] / t, os.X_OK) for t in req_tools)
    )


def ensure_clt_installed(progress: ProgressFn | None = None) -> None:
    """Ensure Apple Command Line Tools are installed; attempt headless softwareupdate when running as root."""
    ok, _ = has_clt_macos_sdk()
    if ok:
        return
    if os.geteuid() != 0:
        raise RuntimeError("未安装 Apple Command Line Tools，请在终端运行 `xcode-select --install` 后重试。")
    if progress:
        progress("init_builder", "检测到未安装 Command Line Tools，正在通过 Apple 官方服务自动安装…", 0.08)
    sentinel = Path("/tmp/.com.apple.dt.CommandLineTools.installondemand.in-progress")
    created_sentinel = False
    try:
        # Reject symlinks in world-writable /tmp (O_NOFOLLOW) so root never touches an arbitrary target.
        fd = os.open(str(sentinel), os.O_WRONLY | os.O_CREAT | os.O_NOFOLLOW, 0o644)
        os.close(fd)
        created_sentinel = True
        listing = subprocess.check_output(
            ["/usr/sbin/softwareupdate", "-l"],
            stderr=subprocess.STDOUT,
            text=True,
            timeout=120,
        )
        labels = re.findall(r"Label:\s*(Command Line Tools[^\n]+)", listing)
        if not labels:
            labels = re.findall(r"\*\s+(Command Line Tools[^\n]+)", listing)
        if not labels:
            raise RuntimeError("未在 Apple softwareupdate 列表中找到 Command Line Tools，请先在终端运行 `xcode-select --install`。")
        label = labels[-1].strip()
        subprocess.run(["/usr/sbin/softwareupdate", "-i", label, "--verbose"], check=True, timeout=1800)
    finally:
        if created_sentinel:
            sentinel.unlink(missing_ok=True)
    ok2, _ = has_clt_macos_sdk()
    if not ok2:
        raise RuntimeError("Command Line Tools 安装后仍不可用，请在终端执行 `xcode-select --install`。")


def detect_dbr_seed_name(path: Path) -> str:
    """Inspect a DBRDISK1 sparse APFS Data seed header and return its canonical data-<N>g.dbr filename."""
    with path.open("rb") as f:
        hdr = f.read(32)
    if len(hdr) < 32 or hdr[:8] != b"DBRDISK1":
        return "data-306g.dbr"
    _magic, version, page, logical, _count = struct.unpack_from("<8sIIQQ", hdr, 0)
    if version != 1 or page != 4096 or logical <= 0:
        return "data-306g.dbr"
    gib = logical // (1024 ** 3)
    if gib == 2:
        return "data-ram2g.dbr"
    if gib > 0:
        return f"data-{gib}g.dbr"
    return "data-306g.dbr"


def extract_firmwares_from_kernel(
    kernel_path: Path,
    workspace: Path,
    pins_dir: Path | None,
    *,
    read_pins_fn: Callable[[Path], dict[str, Any]],
    matches_pin_fn: Callable[[Any, str, int], bool],
) -> list[str]:
    """Extract the device's own 5 build-time firmwares from its own p17 kernel-stable.macho.

    Every extracted file MUST match its exact (sha256, size) entry in `gpu-firmware.pins`
    or `wifi-bdf.pins` before being atomically written to `<workspace>/inputs/`.
    """
    if not kernel_path.is_file() or pins_dir is None:
        return []
    specs = [
        ("gpu-firmware.pins", workspace / "inputs" / "gpu-firmware"),
        ("wifi-bdf.pins", workspace / "inputs" / "wifi-bdf"),
    ]
    needed: list[tuple[str, Path, Any]] = []
    for pins_name, out_dir in specs:
        pins_file = pins_dir / pins_name
        if not pins_file.is_file():
            continue
        pins = read_pins_fn(pins_file)
        for fname, variants in sorted(pins.items()):
            dst = out_dir / fname
            if dst.is_file():
                digest = _sha256_file(dst)
                if matches_pin_fn(variants, digest, dst.stat().st_size):
                    continue
            needed.append((fname, dst, variants))
    if not needed:
        return []

    blob = kernel_path.read_bytes()
    extracted: list[str] = []
    for fname, dst, variants in needed:
        primary_magic = FIRMWARE_MAGICS.get(fname)
        magics = tuple(m for m in (primary_magic, *FIRMWARE_ALT_MAGICS.get(fname, ())) if m)
        if not magics:
            continue
        sizes = sorted({
            int(v[1])
            for v in variants
            if isinstance(v, tuple) and len(v) >= 2 and v[1] is not None and int(v[1]) > 0
        })
        if not sizes:
            continue
        found_bytes: bytes | None = None
        for magic in magics:
            pos = 0
            while True:
                pos = blob.find(magic, pos)
                if pos < 0:
                    break
                for sz in sizes:
                    if pos + sz <= len(blob):
                        cand = blob[pos : pos + sz]
                        digest = hashlib.sha256(cand).hexdigest()
                        if matches_pin_fn(variants, digest, sz):
                            found_bytes = cand
                            break
                if found_bytes is not None:
                    break
                pos += 1
            if found_bytes is not None:
                break
        if found_bytes is not None:
            dst.parent.mkdir(parents=True, exist_ok=True)
            tmp = dst.with_name(f".{dst.name}.{os.getpid()}.tmp")
            tmp.write_bytes(found_bytes)
            os.replace(tmp, dst)
            extracted.append(fname)
    return extracted


def _safe_extract_archive(archive: Path, dst: Path, zstd_bin: Path | None = None) -> None:
    dst.mkdir(parents=True, exist_ok=True)
    name_l = archive.name.lower()
    if name_l.endswith(".zip"):
        with zipfile.ZipFile(archive, "r") as zf:
            for member in zf.infolist():
                norm = os.path.normpath(member.filename)
                if norm.startswith("/") or norm == ".." or norm.startswith("../"):
                    raise ValueError(f"Unsafe zip member: {member.filename}")
            zf.extractall(dst)
    elif name_l.endswith(".tar.zst"):
        if zstd_bin is None:
            raise RuntimeError("zstd binary required to extract .tar.zst archive")
        env = dict(os.environ)
        env["PATH"] = f"{zstd_bin.parent}:{env.get('PATH', '/usr/bin:/bin')}"
        with subprocess.Popen([str(zstd_bin), "--long=31", "-dc", str(archive)], stdout=subprocess.PIPE) as p1:
            try:
                subprocess.run(["/usr/bin/tar", "-xf", "-", "-C", str(dst)], stdin=p1.stdout, env=env, check=True)
            finally:
                if p1.stdout:
                    p1.stdout.close()
            if p1.wait() not in (0, -signal.SIGPIPE):
                raise RuntimeError(f"zstd decompression failed for {archive}")
    else:
        subprocess.run(["/usr/bin/tar", "-xf", str(archive), "-C", str(dst)], check=True)


def _space_free_tmp_root() -> str:
    """Return a whitespace-free temp directory for Autotools/Make builds (DEFAULT_WORKSPACE has spaces)."""
    td = tempfile.gettempdir()
    if td and not any(ch.isspace() for ch in td):
        return td
    return "/tmp"


def _write_exec_atomic(dst: Path, content: str, mode: int = 0o755) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    tmp = dst.with_name(f".{dst.name}.{os.getpid()}.tmp")
    tmp.write_text(content, encoding="utf-8")
    os.chmod(tmp, mode)
    os.replace(tmp, dst)


def _install_bin_atomic(src: Path, dst: Path, mode: int = 0o755) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    tmp = dst.with_name(f".{dst.name}.{os.getpid()}.tmp")
    shutil.copy2(src, tmp)
    os.chmod(tmp, mode)
    os.replace(tmp, dst)


def _ensure_zstd(workspace: Path, dl_dir: Path, progress: ProgressFn | None) -> Path:
    existing = discover_tool(workspace, "zstd")
    if existing:
        return existing
    spec = PINNED_TOOLS["zstd"]
    arc = download_verified(spec["urls"], dl_dir / spec["filename"], spec["sha256"],
                            label="zstd 1.6.0", progress=progress, frac_start=0.10, frac_end=0.14)
    if progress:
        progress("init_builder", "本机编译轻量开源工具 zstd…", 0.15)
    with tempfile.TemporaryDirectory(prefix="opd-build-zstd-", dir=_space_free_tmp_root()) as td:
        td_p = Path(td)
        _safe_extract_archive(arc, td_p)
        src = next(td_p.glob("zstd-*"))
        jobs = str(max(1, os.cpu_count() or 4))
        subprocess.run(["make", "-C", str(src / "programs"), f"-j{jobs}", "zstd"],
                       stdout=subprocess.DEVNULL, check=True)
        out = workspace / "toolchain" / "bin" / "zstd"
        _install_bin_atomic(src / "programs" / "zstd", out)
        return out


def _ensure_python312(workspace: Path, dl_dir: Path, progress: ProgressFn | None) -> Path:
    existing = discover_python311(workspace)
    if existing:
        return existing
    spec = PINNED_TOOLS["python312"]
    arc = download_verified(spec["urls"], dl_dir / spec["filename"], spec["sha256"],
                            label="Python 3.12", progress=progress, frac_start=0.16, frac_end=0.22)
    if progress:
        progress("init_builder", "解压独立 Python 3.12 运行环境…", 0.23)
    py_dst = workspace / "toolchain" / "python"
    with tempfile.TemporaryDirectory(prefix="opd-py-", dir=workspace / "toolchain") as td:
        td_p = Path(td)
        _safe_extract_archive(arc, td_p)
        extracted = td_p / "python"
        if not (extracted / "bin" / "python3").is_file():
            raise RuntimeError("Extracted python-build-standalone missing bin/python3")
        if py_dst.exists():
            shutil.rmtree(py_dst)
        shutil.move(str(extracted), str(py_dst))
    return (py_dst / "bin" / "python3").resolve()


def _ensure_llvm(workspace: Path, dl_dir: Path, zstd_bin: Path, progress: ProgressFn | None) -> Path:
    existing = discover_llvm_bin(workspace)
    if existing:
        return existing
    spec = PINNED_TOOLS["llvm23"]
    arc = download_verified(spec["urls"], dl_dir / spec["filename"], spec["sha256"],
                            label="LLVM 23.1.5", progress=progress, frac_start=0.24, frac_end=0.52,
                            expected_size=int(spec.get("size", 0)))
    if progress:
        progress("init_builder", "解压 LLVM 23.1.5 编译工具链…", 0.54)
    llvm_dst = workspace / "toolchain" / "LLVM-23.1.5-macOS-ARM64"
    with tempfile.TemporaryDirectory(prefix="opd-llvm-", dir=workspace / "toolchain") as td:
        td_p = Path(td)
        _safe_extract_archive(arc, td_p, zstd_bin=zstd_bin)
        extracted = next(td_p.glob("LLVM-*"), td_p)
        if not (extracted / "bin" / "lld-link").is_file():
            raise RuntimeError("Extracted LLVM archive missing bin/lld-link")
        if llvm_dst.exists():
            shutil.rmtree(llvm_dst)
        shutil.move(str(extracted), str(llvm_dst))
    # Keep disk usage tidy after extraction (~830 MiB archive)
    arc.unlink(missing_ok=True)
    return (llvm_dst / "bin").resolve()


def _ensure_cmake_and_ninja(workspace: Path, dl_dir: Path, progress: ProgressFn | None) -> tuple[Path, Path]:
    cmake_bin = discover_tool(workspace, "cmake")
    if not cmake_bin:
        spec = PINNED_TOOLS["cmake"]
        arc = download_verified(spec["urls"], dl_dir / spec["filename"], spec["sha256"],
                                label="CMake 4.5.2", progress=progress, frac_start=0.56, frac_end=0.61)
        if progress:
            progress("init_builder", "解压 CMake…", 0.62)
        cm_dst = workspace / "toolchain" / "cmake"
        with tempfile.TemporaryDirectory(prefix="opd-cmake-", dir=workspace / "toolchain") as td:
            td_p = Path(td)
            _safe_extract_archive(arc, td_p)
            extracted = next(td_p.glob("cmake-*"))
            if cm_dst.exists():
                shutil.rmtree(cm_dst)
            shutil.move(str(extracted), str(cm_dst))
        arc.unlink(missing_ok=True)
        cmake_bin = (cm_dst / "CMake.app" / "Contents" / "bin" / "cmake").resolve()

    ninja_bin = discover_tool(workspace, "ninja")
    if not ninja_bin:
        spec = PINNED_TOOLS["ninja"]
        arc = download_verified(spec["urls"], dl_dir / spec["filename"], spec["sha256"],
                                label="Ninja 1.13.2", progress=progress, frac_start=0.62, frac_end=0.64)
        with tempfile.TemporaryDirectory(prefix="opd-ninja-", dir=dl_dir) as td:
            td_p = Path(td)
            _safe_extract_archive(arc, td_p)
            out = workspace / "toolchain" / "bin" / "ninja"
            _install_bin_atomic(td_p / "ninja", out)
            ninja_bin = out.resolve()
    return cmake_bin, ninja_bin


def mtools_subprocess_env(base_env: dict[str, str] | None = None) -> dict[str, str]:
    """Return a subprocess env for mtools (`mformat`/`mmd`/`mcopy`) that avoids the macOS `LC_ALL=C`
    bug in Homebrew mtools 4.0.51 where `-v UNIXNU_ESP` emits an invalid LFN entry (Issue #340).

    Only overrides locale for the mtools child process; leaves host/XNU build locales untouched.
    """
    env = dict(os.environ if base_env is None else base_env)
    if sys.platform != "darwin":
        return env
    cur = (env.get("LC_ALL") or env.get("LC_CTYPE") or env.get("LANG") or "").strip()
    if cur and ("utf-8" in cur.lower() or "utf8" in cur.lower()):
        return env
    chosen = "en_US.UTF-8"
    try:
        r = subprocess.run(["/usr/bin/locale", "-a"], capture_output=True, text=True, timeout=5)
        if r.returncode == 0:
            avail = {ln.strip() for ln in r.stdout.splitlines() if ln.strip()}
            for cand in ("en_US.UTF-8", "C.UTF-8", "UTF-8"):
                if cand in avail:
                    chosen = cand
                    break
            else:
                utf8 = sorted(x for x in avail if x.lower().endswith(".utf-8"))
                if utf8:
                    chosen = utf8[0]
    except Exception:
        pass
    env["LC_ALL"] = chosen
    env["LANG"] = chosen
    return env


def probe_mformat_healthy(mformat_bin: str | Path, env: dict[str, str] | None = None) -> tuple[bool, str]:
    """Probe whether `mformat -F -v UNIXNU_ESP` creates a FAT32 image accepted by macOS `fsck_msdos -n`.

    Uses `env` verbatim when provided (or `os.environ` when omitted) so callers can test
    specific locales such as `LC_ALL=C` without silent env rewriting. Never raises on
    broken/unexecutable/timed-out binaries; returns `(False, reason)` instead.
    """
    run_env = dict(os.environ if env is None else env)
    try:
        with tempfile.TemporaryDirectory(prefix="opd-mformat-probe-") as td:
            img = Path(td) / "probe.fat"
            img.write_bytes(b"\x00" * (36 * 1024 * 1024))
            r = subprocess.run(
                [str(mformat_bin), "-i", str(img), "-F", "-v", "UNIXNU_ESP", "::"],
                env=run_env,
                capture_output=True,
                text=True,
                timeout=20,
            )
            if r.returncode != 0:
                return False, f"mformat rc={r.returncode}: {(r.stderr or r.stdout).strip()}"
            fsck = Path("/sbin/fsck_msdos")
            if sys.platform == "darwin" and fsck.is_file():
                f = subprocess.run(
                    [str(fsck), "-n", str(img)],
                    env=run_env,
                    capture_output=True,
                    text=True,
                    timeout=20,
                )
                if f.returncode != 0:
                    return False, f"fsck_msdos rc={f.returncode}: {(f.stderr or f.stdout).strip()}"
    except (OSError, subprocess.SubprocessError) as exc:
        return False, str(exc)
    return True, "ok"


def _ensure_dtc_and_mtools(workspace: Path, dl_dir: Path, progress: ProgressFn | None) -> tuple[Path, Path]:
    jobs = str(max(1, os.cpu_count() or 4))
    dtc_bin = discover_tool(workspace, "dtc")
    if not dtc_bin:
        spec = PINNED_TOOLS["dtc"]
        arc = download_verified(spec["urls"], dl_dir / spec["filename"], spec["sha256"],
                                label="dtc 1.7.2", progress=progress, frac_start=0.64, frac_end=0.66)
        if progress:
            progress("init_builder", "本机编译设备树编译器 dtc…", 0.67)
        with tempfile.TemporaryDirectory(prefix="opd-dtc-", dir=_space_free_tmp_root()) as td:
            td_p = Path(td)
            _safe_extract_archive(arc, td_p)
            src = next(td_p.glob("dtc-*"))
            subprocess.run(
                ["make", "-C", str(src), f"-j{jobs}", "NO_PYTHON=1", "NO_YAML=1",
                 "NO_VALGRIND=1", "PKG_CONFIG=false", "WARNINGS=-Wall", "dtc"],
                stdout=subprocess.DEVNULL,
                check=True,
            )
            out = workspace / "toolchain" / "bin" / "dtc"
            _install_bin_atomic(src / "dtc", out)
            dtc_bin = out.resolve()

    mformat_bin = discover_tool(workspace, "mformat")
    mcopy_bin = discover_tool(workspace, "mcopy")
    if mformat_bin and mcopy_bin:
        # Probe under LC_ALL=C (the strict XNU build locale) so Homebrew mtools 4.0.51
        # is detected as broken and replaced with pinned mtools 4.0.48 (Issue #340).
        c_probe_env = dict(os.environ)
        c_probe_env["LC_ALL"] = "C"
        c_probe_env["LANG"] = "C"
        ok_mf, _reason_mf = probe_mformat_healthy(mformat_bin, env=c_probe_env)
        if not ok_mf:
            mformat_bin = None
            mcopy_bin = None
    if not (mformat_bin and mcopy_bin):
        spec = PINNED_TOOLS["mtools"]
        arc = download_verified(spec["urls"], dl_dir / spec["filename"], spec["sha256"],
                                label="mtools 4.0.48", progress=progress, frac_start=0.68, frac_end=0.71)
        if progress:
            progress("init_builder", "本机编译 FAT32 载荷打包工具 mtools…", 0.72)
        with tempfile.TemporaryDirectory(prefix="opd-mtools-", dir=_space_free_tmp_root()) as td:
            td_p = Path(td)
            _safe_extract_archive(arc, td_p)
            src = next(td_p.glob("mtools-*"))
            subprocess.run(["./configure", "--disable-xdf", "--without-x"],
                           cwd=str(src), stdout=subprocess.DEVNULL, check=True)
            subprocess.run(["make", f"-j{jobs}", "mtools"],
                           cwd=str(src), stdout=subprocess.DEVNULL, check=True)
            bin_dir = workspace / "toolchain" / "bin"
            mtools_out = bin_dir / "mtools"
            _install_bin_atomic(src / "mtools", mtools_out)
            for alias in ("mformat", "mcopy", "mdir", "mmd"):
                link = bin_dir / alias
                if link.is_symlink() or link.exists():
                    link.unlink()
                link.symlink_to("mtools")
            mformat_bin = (bin_dir / "mformat").resolve()
    return dtc_bin, mformat_bin


def ensure_clt_xnu_sdk(
    workspace: Path,
    llvm_bin: Path,
    unixnu_dir: Path | None,
    dl_dir: Path,
    progress: ProgressFn | None = None,
) -> dict[str, Path] | None:
    """Create a CLT-only XNU kernel SDK + iig + xcodebuild shim when full Xcode is absent.

    Uses ONLY the tablet's own Apple Command Line Tools (`clang`, `ld`, `migcom`, `MacOSX.sdk`)
    plus open-source `Nyktis/iig-port` compiled against `llvm_bin/../lib/libclang.dylib`.
    """
    if has_full_xcode_iphoneos():
        return None
    paths = clt_xnu_shim_paths(workspace)
    if has_clt_xnu_shim(workspace):
        return paths

    clt_usr = Path("/Library/Developer/CommandLineTools/usr")
    if not (clt_usr / "bin" / "clang").is_file():
        # Support full Xcode installed without optional iphoneos platform SDK
        try:
            xc_clang = Path(subprocess.check_output(["xcrun", "--find", "clang"], text=True).strip())
            if xc_clang.is_file() and (xc_clang.parent.parent / "bin" / "ld").is_file():
                clt_usr = xc_clang.parent.parent
        except Exception:
            pass
    if not (clt_usr / "bin" / "clang").is_file():
        raise RuntimeError("Apple Command Line Tools (/Library/Developer/CommandLineTools) or Xcode clang not found")
    macos_sdk = Path(
        subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
    )
    llvm_root = llvm_bin.parent
    libclang = llvm_root / "lib" / "libclang.dylib"
    clang_inc = llvm_root / "include"
    if not libclang.is_file() or not (clang_inc / "clang-c" / "Index.h").is_file():
        raise RuntimeError(f"libclang.dylib or clang-c/Index.h missing under {llvm_root}")
    clang_res_root = llvm_root / "lib" / "clang"
    res_dirs = (
        sorted(
            (d for d in clang_res_root.iterdir() if d.is_dir()),
            key=lambda p: tuple(int(x) for x in re.findall(r"\d+", p.name)) or (0,),
            reverse=True,
        )
        if clang_res_root.is_dir()
        else []
    )
    if not res_dirs:
        raise RuntimeError(f"Clang resource directory missing under {clang_res_root}")
    res_dir = res_dirs[0]

    # 1. Build open-source iig-port against libclang.dylib (linked by full path so system libc++ is used)
    spec = PINNED_TOOLS["iig-port"]
    arc = download_verified(spec["urls"], dl_dir / spec["filename"], spec["sha256"],
                            label="iig-port", progress=progress, frac_start=0.73, frac_end=0.75)
    if progress:
        progress("init_builder", "构建免 Xcode 的 CLT 内核编译桥接（iig + iPhoneOS SDK 适配层）…", 0.76)

    tools_bin = paths["tools_bin"]
    tools_lib = paths["tools_lib"]
    tools_bin.mkdir(parents=True, exist_ok=True)
    tools_lib.mkdir(parents=True, exist_ok=True)

    iig_real = tools_bin / "iig-bin"
    with tempfile.TemporaryDirectory(prefix="opd-iig-", dir=_space_free_tmp_root()) as td:
        td_p = Path(td)
        _safe_extract_archive(arc, td_p)
        src = next(td_p.glob("iig-port-*"))
        iig_tmp = td_p / "iig-bin"
        subprocess.run([
            str(clt_usr / "bin" / "clang++"), "-O2", "-std=c++17",
            "-isysroot", str(macos_sdk),
            f"-I{clang_inc}", str(src / "iig.cpp"), str(libclang),
            f"-Wl,-rpath,{llvm_root / 'lib'}", "-o", str(iig_tmp),
        ], check=True)
        _install_bin_atomic(iig_tmp, iig_real)

    # Wrapper passes LLVM's resource-dir when not explicitly supplied by caller
    iig_wrapper = tools_bin / "iig"
    _write_exec_atomic(
        iig_wrapper,
        "#!/bin/sh\n"
        f"RES={shlex.quote(str(res_dir))}\n"
        'has_res=0\n'
        'for a in "$@"; do\n'
        '  case "$a" in -resource-dir|-resource-dir=*) has_res=1 ;; esac\n'
        'done\n'
        'if [ "$has_res" = 1 ]; then\n'
        f'  exec {shlex.quote(str(iig_real))} "$@"\n'
        'fi\n'
        f'exec {shlex.quote(str(iig_real))} "$@" -resource-dir "$RES"\n',
    )

    # Populate ONLY libclang.dylib in tools_lib so toolchain.py's DYLD_LIBRARY_PATH never shadows libc++.dylib
    lc_link = tools_lib / "libclang.dylib"
    if lc_link.is_symlink() or lc_link.exists():
        lc_link.unlink()
    lc_link.symlink_to(libclang)

    tool_links = {
        "clang": clt_usr / "bin" / "clang",
        "clang++": clt_usr / "bin" / "clang++",
        "ld": clt_usr / "bin" / "ld",
        "ld-classic": clt_usr / "bin" / "ld",
        "migcom": clt_usr / "libexec" / "migcom",
    }
    for name, target in tool_links.items():
        if not target.is_file():
            raise RuntimeError(f"Expected CLT tool missing: {target}")
        dst = tools_bin / name
        if dst.is_symlink() or dst.exists():
            dst.unlink()
        dst.symlink_to(target)

    # 2. Populate synthetic iPhoneOS SDK pointing at CLT MacOSX.sdk + triple-aware TargetConditionals.h
    sdk_root = paths["sdk"]
    sdk_inc = sdk_root / "usr" / "include"
    sdk_inc.mkdir(parents=True, exist_ok=True)
    macos_inc = macos_sdk / "usr" / "include"
    for entry in macos_inc.iterdir():
        if entry.name == "TargetConditionals.h":
            continue
        link = sdk_inc / entry.name
        if link.is_symlink() and not link.exists():
            link.unlink()
        elif link.is_symlink() or link.exists():
            continue
        link.symlink_to(entry)

    tc_src = unixnu_dir / "scripts" / "linux" / "TargetConditionals.h" if unixnu_dir else None
    tc_dst = sdk_inc / "TargetConditionals.h"
    if tc_src and tc_src.is_file():
        shutil.copy2(tc_src, tc_dst)
    else:
        tc_dst.write_text(FALLBACK_TARGET_CONDITIONALS_H, encoding="utf-8")

    sdk_lib = sdk_root / "usr" / "lib"
    if sdk_lib.is_symlink() or sdk_lib.exists():
        if sdk_lib.is_symlink() or sdk_lib.is_file():
            sdk_lib.unlink()
        else:
            shutil.rmtree(sdk_lib)
    sdk_lib.symlink_to(macos_sdk / "usr" / "lib")

    plist_obj = {
        "CanonicalName": "iphoneos17.0",
        "DisplayName": "iOS 17.0 (OPD2515 CLT Shim)",
        "MinimalDisplayName": "17.0",
        "Version": "17.0",
        "IsBaseSDK": "YES",
        "DefaultDeploymentTarget": "17.0",
        "DefaultProperties": {
            "PLATFORM_NAME": "iphoneos",
            "IPHONEOS_DEPLOYMENT_TARGET": "17.0",
        },
        "SupportedTargets": {
            "iphoneos": {
                "Archs": ["arm64", "arm64e"],
                "DefaultDeploymentTarget": "17.0",
                "MinimumDeploymentTarget": "17.0",
                "LLVMTargetTripleSys": "ios",
                "LLVMTargetTripleVendor": "apple",
                "PlatformFamilyName": "iOS",
            }
        },
    }
    (sdk_root / "SDKSettings.plist").write_bytes(plistlib.dumps(plist_obj))

    # 3. Install xcodebuild shim ONLY for single-file libfirehose_kernel
    xb_bin = paths["xcodebuild_bin"]
    xb_path = xb_bin / "xcodebuild"
    _write_exec_atomic(xb_path, CLT_XCODEBUILD_SHIM)
    return paths


def bootstrap_kernel_toolchain(
    workspace: Path,
    unixnu_dir: Path | None = None,
    progress: ProgressFn | None = None,
) -> dict[str, str]:
    """Ensure all open-source tools needed for kernel + payload OTA build exist inside workspace."""
    tc = workspace / "toolchain"
    dl_dir = tc / "downloads"
    (tc / "bin").mkdir(parents=True, exist_ok=True)
    dl_dir.mkdir(parents=True, exist_ok=True)

    ensure_clt_installed(progress=progress)
    zstd_bin = _ensure_zstd(workspace, dl_dir, progress)
    py_bin = _ensure_python312(workspace, dl_dir, progress)
    llvm_bin = _ensure_llvm(workspace, dl_dir, zstd_bin, progress)
    cmake_bin, ninja_bin = _ensure_cmake_and_ninja(workspace, dl_dir, progress)
    dtc_bin, mformat_bin = _ensure_dtc_and_mtools(workspace, dl_dir, progress)
    clt_shim = ensure_clt_xnu_sdk(workspace, llvm_bin, unixnu_dir, dl_dir, progress)

    return {
        "zstd": str(zstd_bin),
        "python3": str(py_bin),
        "llvm_bin": str(llvm_bin),
        "cmake": str(cmake_bin),
        "ninja": str(ninja_bin),
        "dtc": str(dtc_bin),
        "mformat": str(mformat_bin),
        "clt_xnu_sdk": str(clt_shim["sdk"]) if clt_shim else "",
    }


def gpu_toolchain_env(workspace: Path, base_env: dict[str, str]) -> dict[str, str]:
    """Return environment with self-contained workspace Rust/Cargo/GPU tool paths prioritized."""
    env = dict(base_env)
    tc = workspace / "toolchain"
    ws_rustup = tc / "rustup"
    ws_cargo = tc / "cargo"
    if (ws_cargo / "bin" / "cargo").is_file() and ws_rustup.is_dir():
        env["RUSTUP_HOME"] = str(ws_rustup)
        env["CARGO_HOME"] = str(ws_cargo)
    extra_bins = [
        str(ws_cargo / "bin"),
        str(tc / "bin"),
        str(tc / "bison" / "bin"),
        str(tc / "glslang" / "bin"),
        "/opt/homebrew/opt/bison/bin",
        "/usr/local/opt/bison/bin",
    ]
    if not env.get("OPD_PYTHON311_BIN"):
        extra_bins.append(str(tc / "python" / "bin"))
    llvm_bin = discover_llvm_bin(workspace)
    if llvm_bin:
        extra_bins.append(str(llvm_bin))
    cur = [p for p in env.get("PATH", "").split(":") if p]
    env["PATH"] = ":".join(dict.fromkeys([p for p in extra_bins if Path(p).is_dir()] + cur))
    return env


def bootstrap_gpu_toolchain(
    workspace: Path,
    progress: ProgressFn | None = None,
) -> dict[str, str]:
    """On-demand bootstrap of open-source tools needed ONLY when AdrenoMetal commit changes."""
    tc = workspace / "toolchain"
    dl_dir = tc / "downloads"
    (tc / "bin").mkdir(parents=True, exist_ok=True)
    dl_dir.mkdir(parents=True, exist_ok=True)
    jobs = str(max(1, os.cpu_count() or 4))

    # 1. glslangValidator (official prebuilt macOS universal binary) + glslc/spirv-val fallback wrappers
    glslang_bin = discover_tool(workspace, "glslangValidator")
    if not glslang_bin:
        spec = PINNED_TOOLS["glslang"]
        arc = download_verified(spec["urls"], dl_dir / spec["filename"], spec["sha256"],
                                label="glslang 16.7.0", progress=progress, stage="local_build",
                                frac_start=0.41, frac_end=0.42)
        g_dst = tc / "glslang"
        with tempfile.TemporaryDirectory(prefix="opd-glslang-", dir=tc) as td:
            td_p = Path(td)
            _safe_extract_archive(arc, td_p)
            if g_dst.exists():
                shutil.rmtree(g_dst)
            shutil.move(str(td_p), str(g_dst))
        os.chmod(g_dst, 0o755)
        arc.unlink(missing_ok=True)
        glslang_bin = (g_dst / "bin" / "glslangValidator").resolve()
        # Symlink glslangValidator into tc/bin so glslc shim finds it reliably
        g_link = tc / "bin" / "glslangValidator"
        if g_link.is_symlink() or g_link.exists():
            g_link.unlink()
        g_link.symlink_to(glslang_bin)

    if not discover_tool(workspace, "glslc"):
        _write_exec_atomic(tc / "bin" / "glslc", GLSLC_SHIM)
    if not discover_tool(workspace, "spirv-val"):
        _write_exec_atomic(tc / "bin" / "spirv-val", SPIRV_VAL_SHIM)

    # 2. Bison >= 3.7 (macOS ships 2.3; Mesa IR3 parser requires >= 3.7).
    # Build inside a space-free temp dir with space-free --prefix + DESTDIR staging, then wrap
    # with BISON_PKGDATADIR so spaces in DEFAULT_WORKSPACE (`Application Support`) never break Autotools.
    bison_bin = discover_tool(workspace, "bison", min_bison=True)
    if not bison_bin:
        spec = PINNED_TOOLS["bison"]
        arc = download_verified(spec["urls"], dl_dir / spec["filename"], spec["sha256"],
                                label="Bison 3.8.2", progress=progress, stage="local_build",
                                frac_start=0.42, frac_end=0.43)
        if progress:
            progress("local_build", "按需构建 GPU 着色器解析器 Bison 3.8.2…", 0.43)
        b_dst = tc / "bison"
        with tempfile.TemporaryDirectory(prefix="opd-bison-", dir=_space_free_tmp_root()) as td:
            td_p = Path(td)
            stage_root = td_p / "stage"
            _safe_extract_archive(arc, td_p)
            src = next(td_p.glob("bison-*"))
            subprocess.run(["./configure", "--prefix=/usr/local", "--disable-nls"],
                           cwd=str(src), stdout=subprocess.DEVNULL, check=True)
            subprocess.run(["make", f"-j{jobs}"], cwd=str(src), stdout=subprocess.DEVNULL, check=True)
            subprocess.run(["make", f"DESTDIR={stage_root}", "install"],
                           cwd=str(src), stdout=subprocess.DEVNULL, check=True)
            staged_bin = stage_root / "usr" / "local" / "bin" / "bison"
            staged_share = stage_root / "usr" / "local" / "share" / "bison"
            if b_dst.exists():
                shutil.rmtree(b_dst)
            (b_dst / "bin").mkdir(parents=True, exist_ok=True)
            (b_dst / "share").mkdir(parents=True, exist_ok=True)
            bison_real = b_dst / "bin" / "bison-bin"
            _install_bin_atomic(staged_bin, bison_real)
            share_dst = b_dst / "share" / "bison"
            if staged_share.is_dir():
                shutil.copytree(staged_share, share_dst)
            os.chmod(b_dst, 0o755)
            _write_exec_atomic(
                b_dst / "bin" / "bison",
                "#!/bin/sh\n"
                f"export BISON_PKGDATADIR={shlex.quote(str(share_dst.resolve()))}\n"
                f'exec {shlex.quote(str(bison_real.resolve()))} "$@"\n',
            )
        arc.unlink(missing_ok=True)
        bison_bin = (b_dst / "bin" / "bison").resolve()

    # 3. Rust 1.98.0 + rust-src inside workspace/toolchain/{rustup,cargo} (root-safe & isolated)
    ws_rustup = tc / "rustup"
    ws_cargo = tc / "cargo"
    rust_env = propagate_system_proxy(dict(os.environ))
    rust_env["RUSTUP_HOME"] = str(ws_rustup)
    rust_env["CARGO_HOME"] = str(ws_cargo)
    rust_env["PATH"] = f"{ws_cargo / 'bin'}:{rust_env.get('PATH', '/usr/bin:/bin')}"

    need_rust = True
    if (ws_cargo / "bin" / "rustc").is_file():
        chk = subprocess.run(
            [str(ws_cargo / "bin" / "rustc"), "+1.98.0", "--print", "sysroot"],
            env=rust_env,
            capture_output=True,
            text=True,
            check=False,
        )
        if chk.returncode == 0:
            sr = Path(chk.stdout.strip())
            if (sr / "lib/rustlib/src/rust/library/core/src/lib.rs").is_file():
                need_rust = False

    if need_rust:
        spec = PINNED_TOOLS["rustup-init"]
        rinit = download_verified(spec["urls"], dl_dir / spec["filename"], spec["sha256"],
                                  label="rustup-init 1.29.0", progress=progress, stage="local_build",
                                  frac_start=0.43, frac_end=0.44)
        os.chmod(rinit, 0o755)
        if progress:
            progress("local_build", "按需安装隔离 Rust 1.98.0 + rust-src 工具链…", 0.44)
        subprocess.run(
            [str(rinit), "-y", "--no-modify-path", "--profile", "minimal",
             "--default-toolchain", "1.98.0", "--component", "rust-src"],
            env=rust_env,
            check=True,
        )

    return {
        "glslangValidator": str(glslang_bin),
        "bison": str(bison_bin),
        "rustup_home": str(ws_rustup),
        "cargo_home": str(ws_cargo),
    }


def main(argv: list[str] | None = None) -> int:
    import argparse

    ap = argparse.ArgumentParser(description="OPD2515 self-contained OTA toolchain helper")
    sub = ap.add_subparsers(dest="cmd", required=True)
    p_z = sub.add_parser("ensure-zstd", help="Locate or bootstrap pinned open-source zstd binary")
    p_z.add_argument(
        "--workspace",
        type=Path,
        default=Path("/Library/Application Support/OPDUpdater/builder"),
    )
    args = ap.parse_args(argv)
    if args.cmd == "ensure-zstd":
        ws = args.workspace.resolve()
        existing = discover_tool(ws, "zstd")
        if existing:
            print(str(existing))
            return 0
        ensure_clt_installed(None)
        dl_dir = ws / "toolchain" / "downloads"
        dl_dir.mkdir(parents=True, exist_ok=True)
        z = _ensure_zstd(ws, dl_dir, None)
        print(str(z))
        return 0
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
