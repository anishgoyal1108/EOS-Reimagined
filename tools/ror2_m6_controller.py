#!/usr/bin/env python3
"""Fail-closed controller for an authorized two-instance RoR2 M6 evidence run.

The controller prepares files and performs reversible DLL deployment.  It never
launches the game, drives the UI, or infers game-level success from log files.
"""

from __future__ import annotations

import argparse
import copy
import ctypes
import datetime as dt
import hashlib
import json
import os
import pathlib
import re
import shutil
import sys
import tempfile
import uuid
import zlib
from typing import Any


ACTIVE_SDK = "EOSSDK-Win64-Shipping.dll"
RENAMED_EMULATOR = "EOSSDKOriginal.dll"
ASAN_RUNTIME = "clang_rt.asan_dynamic-x86_64.dll"
GAME_EXE = "Risk of Rain 2.exe"
SDK_RELATIVE_DIRECTORY = pathlib.Path("Risk of Rain 2_Data/Plugins/x86_64")
STATE_NAME = "m6-controller-state.json"
PLAN_NAME = "capture-plan.json"
FINAL_MANIFEST_NAME = "final-manifest.json"
SCHEMA_VERSION = 2
ASAN_EXECUTION_PROFILE = "asan_instrumented_v1"
RELEASE_EXECUTION_PROFILE = "release_uninstrumented_v1"
EXECUTION_PROFILES = {ASAN_EXECUTION_PROFILE, RELEASE_EXECUTION_PROFILE}
ASAN_LAUNCHER_MODE = "emulator_proxy_dual_direct"
RELEASE_LAUNCHER_MODE = "emulator_proxy_dual_direct_release"
RELEASE_DETECTOR_CONTRACT = "none"
RELEASE_MEMORY_SAFETY_CONTRACT = "external_process_resource_sampling_v1"

EXPECTED_GENUINE_SHA256 = (
    "2DA698F28C0F73ADBF420321D8AA3D7DB20A64BFCC74FE2947284E4A012206A8")
EXPECTED_EMULATOR_SHA256 = (
    "CDD48003CC6B29DB5F351646AF6CC2C6C4071C48F98F20E97DD9EDD8A4762489")
EXPECTED_RELEASE_EMULATOR_SHA256 = (
    "CCFF0B2327E818386D2B8CB99B1E0613689487C73D4FEC9777EC372E54F78E05")
EXPECTED_PROXY_SHA256 = (
    "955A154328B4C30E44072E14180777EBDF0CF55F77068B4137756FE0AE642E59")
EXPECTED_LAUNCHER_SHA256 = (
    "C5C4B9FD2A00FB22D1348582186E5F66D7051E36408F6AE8F001669F6B6F59F6")
EXPECTED_LAUNCHER_BYTE_COUNT = 240128
EXPECTED_ASAN_RUNTIME_SHA256 = (
    "D7CB4DA3BAC32D7D3AF185BE4703F90F7B46C329F35BA095A47B872BF0B92220")

LABEL_RE = re.compile(r"^[A-Za-z0-9._-]{1,64}$")
ROTATED_TRACE_RE = re.compile(r"^trace\.([1-9]|[1-5][0-9]|6[0-4])\.jsonl$")
ASAN_LOG_RE = re.compile(r"^asan\.([1-9][0-9]*)$")
ASAN_LOG_MAX_BYTES = 64 * 1024 * 1024
UI_SCREENSHOT_RE = re.compile(r"^(?:host|client)-[0-9]{4}-[a-z0-9][a-z0-9-]*\.png$")
UI_SCREENSHOT_WIDTH = 1280
UI_SCREENSHOT_HEIGHT = 720
UI_SCREENSHOT_MAX_FILE_BYTES = 16 * 1024 * 1024
UI_SCREENSHOT_MAX_COUNT = 128
UI_SCREENSHOT_MAX_TOTAL_BYTES = 256 * 1024 * 1024
PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
BLOCKED_PROCESS_NAMES = {GAME_EXE.casefold(), "ror2_instance_launcher.exe".casefold()}
OWNED_GAME_ARGS = (
    "-screen-fullscreen 0 -screen-width 1280 -screen-height 720 "
    "--enableCrossplay -monitor 2")
DEFAULT_GAME_ARGS = ""
VALID_CONTROLLER_STATUSES = {
    "prepared", "deploying", "deployed", "restoring", "restored",
    "recovery_required", "finalized",
}

RELATIVE_FILES = {
    "launcher": pathlib.Path("launch/ror2_instance_launcher.exe"),
    "launcher_ini": pathlib.Path("launch/ror2_launch.ini"),
    "launch_manifest": pathlib.Path("launch/launch-manifest.ini"),
    "capture_plan": pathlib.Path(PLAN_NAME),
    "recovery_sdk": pathlib.Path("recovery/EOSSDK-Win64-Shipping.official.dll"),
    "recovery_asan_runtime": pathlib.Path(
        "recovery/clang_rt.asan_dynamic-x86_64.preexisting.dll"),
    "host_config": pathlib.Path("host/config/eosr.json"),
    "client_config": pathlib.Path("client/config/eosr.json"),
    "host_proxy_log": pathlib.Path("host/logs/proxy.jsonl"),
    "client_proxy_log": pathlib.Path("client/logs/proxy.jsonl"),
    "host_unity_log": pathlib.Path("host/logs/unity.log"),
    "client_unity_log": pathlib.Path("client/logs/unity.log"),
    "host_asan_exit_marker": pathlib.Path("host/detector/process-exit.ini"),
    "client_asan_exit_marker": pathlib.Path("client/detector/process-exit.ini"),
    # Release-mode markers use the same fixed role-local files without making
    # any detector claim.  The aliases keep the ASan schema-v2 layout stable.
    "host_process_exit_marker": pathlib.Path("host/detector/process-exit.ini"),
    "client_process_exit_marker": pathlib.Path("client/detector/process-exit.ini"),
    "final_manifest": pathlib.Path("audit") / FINAL_MANIFEST_NAME,
}

RELATIVE_DIRS = {
    "launch": pathlib.Path("launch"),
    "recovery": pathlib.Path("recovery"),
    "audit": pathlib.Path("audit"),
    "ui": pathlib.Path("ui"),
    "host_profile": pathlib.Path("host/profile"),
    "host_config_dir": pathlib.Path("host/config"),
    "host_run": pathlib.Path("host/run"),
    "host_logs": pathlib.Path("host/logs"),
    "host_detector": pathlib.Path("host/detector"),
    "client_profile": pathlib.Path("client/profile"),
    "client_config_dir": pathlib.Path("client/config"),
    "client_run": pathlib.Path("client/run"),
    "client_logs": pathlib.Path("client/logs"),
    "client_detector": pathlib.Path("client/detector"),
}

FRESH_OUTPUT_KEYS = (
    "launch_manifest", "host_proxy_log", "client_proxy_log",
    "host_unity_log", "client_unity_log",
    "host_asan_exit_marker", "client_asan_exit_marker",
)

RELEASE_FRESH_OUTPUT_KEYS = (
    "launch_manifest", "host_proxy_log", "client_proxy_log",
    "host_unity_log", "client_unity_log",
    "host_process_exit_marker", "client_process_exit_marker",
)


class M6Error(RuntimeError):
    """A safety or provenance requirement was not met."""


def utc_now() -> str:
    return dt.datetime.now(dt.timezone.utc).isoformat().replace("+00:00", "Z")


def _validate_execution_profile(value: object) -> str:
    if value not in EXECUTION_PROFILES:
        raise M6Error(f"unsupported execution profile: {value!r}")
    return str(value)


def _launcher_mode(execution_profile: str) -> str:
    profile = _validate_execution_profile(execution_profile)
    return (RELEASE_LAUNCHER_MODE if profile == RELEASE_EXECUTION_PROFILE
            else ASAN_LAUNCHER_MODE)


def _fresh_output_keys(execution_profile: str) -> tuple[str, ...]:
    profile = _validate_execution_profile(execution_profile)
    return (RELEASE_FRESH_OUTPUT_KEYS if profile == RELEASE_EXECUTION_PROFILE
            else FRESH_OUTPUT_KEYS)


def _state_execution_profile(state: dict[str, Any]) -> str:
    options = state.get("prepare_options")
    if not isinstance(options, dict):
        raise M6Error("controller state has no valid prepare options")
    return _validate_execution_profile(
        options.get("execution_profile", ASAN_EXECUTION_PROFILE))


def expected_hashes(
        execution_profile: str = ASAN_EXECUTION_PROFILE) -> dict[str, str]:
    profile = _validate_execution_profile(execution_profile)
    result = {
        "genuine": EXPECTED_GENUINE_SHA256.upper(),
        "emulator": (EXPECTED_RELEASE_EMULATOR_SHA256.upper()
                     if profile == RELEASE_EXECUTION_PROFILE
                     else EXPECTED_EMULATOR_SHA256.upper()),
        "proxy": EXPECTED_PROXY_SHA256.upper(),
        "launcher": EXPECTED_LAUNCHER_SHA256.upper(),
    }
    if profile == ASAN_EXECUTION_PROFILE:
        result["asan_runtime"] = EXPECTED_ASAN_RUNTIME_SHA256.upper()
    return result


def asan_log_prefix(root: pathlib.Path, role: str) -> pathlib.Path:
    return artifact_dirs(root)[f"{role}_detector"] / "asan"


def build_asan_options(prefix: pathlib.Path) -> str:
    value = str(prefix)
    if not prefix.is_absolute() or any(character in value for character in '"\r\n\0'):
        raise M6Error("ASan log prefix must be an absolute Windows-safe path")
    return (
        "abort_on_error=1:allocator_may_return_null=0:detect_leaks=0:exitcode=86:"
        f'halt_on_error=1:log_path="{value}":print_summary=1:verbosity=1')


def sha256_file(path: pathlib.Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for block in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest().upper()


def _validated_ui_screenshot(path: pathlib.Path) -> dict[str, Any]:
    try:
        with path.open("rb") as source:
            content = source.read(UI_SCREENSHOT_MAX_FILE_BYTES + 1)
    except OSError as error:
        raise M6Error(f"could not read UI screenshot: {path.name}") from error
    if len(content) > UI_SCREENSHOT_MAX_FILE_BYTES:
        raise M6Error(
            f"UI screenshot exceeds {UI_SCREENSHOT_MAX_FILE_BYTES} bytes: {path.name}")
    if not content.startswith(PNG_SIGNATURE):
        raise M6Error(f"UI screenshot has an invalid PNG signature: {path.name}")

    offset = len(PNG_SIGNATURE)
    chunk_index = 0
    saw_idat = False
    idat_byte_count = 0
    idat_ended = False
    saw_iend = False
    while offset < len(content):
        if len(content) - offset < 12:
            raise M6Error(f"UI screenshot has a truncated PNG chunk: {path.name}")
        chunk_length = int.from_bytes(content[offset:offset + 4], "big")
        chunk_type = content[offset + 4:offset + 8]
        data_start = offset + 8
        data_end = data_start + chunk_length
        chunk_end = data_end + 4
        if chunk_end > len(content):
            raise M6Error(f"UI screenshot has a truncated PNG chunk: {path.name}")
        if len(chunk_type) != 4 or any(
                byte not in range(ord("A"), ord("Z") + 1) and
                byte not in range(ord("a"), ord("z") + 1)
                for byte in chunk_type):
            raise M6Error(f"UI screenshot has an invalid PNG chunk type: {path.name}")
        stored_crc = int.from_bytes(content[data_end:chunk_end], "big")
        actual_crc = zlib.crc32(chunk_type)
        actual_crc = zlib.crc32(memoryview(content)[data_start:data_end], actual_crc)
        if stored_crc != actual_crc & 0xFFFFFFFF:
            chunk_label = chunk_type.decode("ascii", errors="replace")
            raise M6Error(
                f"UI screenshot PNG {chunk_label} CRC mismatch: {path.name}")

        if chunk_index == 0:
            if chunk_type != b"IHDR" or chunk_length != 13:
                raise M6Error(
                    f"UI screenshot must begin with a 13-byte PNG IHDR: {path.name}")
            ihdr = content[data_start:data_end]
            width = int.from_bytes(ihdr[0:4], "big")
            height = int.from_bytes(ihdr[4:8], "big")
            bit_depth, color_type, compression, filter_method, interlace = ihdr[8:13]
            valid_depths = {
                0: {1, 2, 4, 8, 16},
                2: {8, 16},
                3: {1, 2, 4, 8},
                4: {8, 16},
                6: {8, 16},
            }
            if (color_type not in valid_depths or
                    bit_depth not in valid_depths[color_type] or
                    compression != 0 or filter_method != 0 or interlace not in {0, 1}):
                raise M6Error(f"UI screenshot has an invalid PNG IHDR: {path.name}")
            if width != UI_SCREENSHOT_WIDTH or height != UI_SCREENSHOT_HEIGHT:
                raise M6Error(
                    "UI screenshot must be exactly "
                    f"{UI_SCREENSHOT_WIDTH}x{UI_SCREENSHOT_HEIGHT}: {path.name}")
        elif chunk_type == b"IHDR":
            raise M6Error(f"UI screenshot has a duplicate PNG IHDR: {path.name}")

        if chunk_type == b"IDAT":
            if idat_ended:
                raise M6Error(
                    f"UI screenshot has non-consecutive PNG IDAT chunks: {path.name}")
            saw_idat = True
            idat_byte_count += chunk_length
        elif saw_idat and chunk_type != b"IEND":
            idat_ended = True
        if chunk_type == b"IEND":
            if chunk_length != 0 or not saw_idat or idat_byte_count == 0:
                raise M6Error(f"UI screenshot has an invalid PNG IEND: {path.name}")
            if chunk_end != len(content):
                raise M6Error(f"UI screenshot has bytes after PNG IEND: {path.name}")
            saw_iend = True
            break

        offset = chunk_end
        chunk_index += 1

    if not saw_iend:
        raise M6Error(f"UI screenshot has no PNG IEND: {path.name}")
    return {
        "byte_count": len(content),
        "sha256": hashlib.sha256(content).hexdigest().upper(),
        "media_type": "image/png",
        "pixel_dimensions": {
            "width": UI_SCREENSHOT_WIDTH,
            "height": UI_SCREENSHOT_HEIGHT,
        },
        "validation_scope": "png_structure_crc_and_dimensions_only",
        "semantic_state_claim": "none",
    }


def hash_if_file(path: pathlib.Path) -> str | None:
    try:
        if path.is_symlink() or not path.is_file():
            return None
        return sha256_file(path)
    except OSError:
        return None


def canonical_bytes(value: object) -> bytes:
    return json.dumps(value, sort_keys=True, separators=(",", ":"),
                      ensure_ascii=False).encode("utf-8")


def same_path(left: pathlib.Path, right: pathlib.Path) -> bool:
    return os.path.normcase(os.path.abspath(str(left))) == os.path.normcase(
        os.path.abspath(str(right)))


def is_within(path: pathlib.Path, parent: pathlib.Path) -> bool:
    try:
        path.resolve(strict=False).relative_to(parent.resolve(strict=False))
        return True
    except ValueError:
        return False


def require_absolute_directory(path: pathlib.Path, label: str) -> pathlib.Path:
    if not path.is_absolute() or path.is_symlink() or not path.is_dir():
        raise M6Error(f"{label} must be an existing absolute non-symlink directory")
    return path.resolve(strict=True)


def require_absolute_file(path: pathlib.Path, label: str) -> pathlib.Path:
    if not path.is_absolute() or path.is_symlink() or not path.is_file():
        raise M6Error(f"{label} must be an existing absolute non-symlink file")
    return path.resolve(strict=True)


def require_hash(path: pathlib.Path, expected: str, label: str) -> None:
    actual = sha256_file(path)
    if actual != expected.upper():
        raise M6Error(
            f"{label} SHA-256 mismatch: expected {expected.upper()}, found {actual}")


def require_no_symlink_chain(path: pathlib.Path, root: pathlib.Path, label: str) -> None:
    root = root.resolve(strict=True)
    candidate = path
    if not is_within(candidate, root):
        raise M6Error(f"{label} escapes the artifact root")
    while not same_path(candidate, root):
        if candidate.exists() and candidate.is_symlink():
            raise M6Error(f"{label} contains a symlink")
        parent = candidate.parent
        if same_path(parent, candidate):
            raise M6Error(f"{label} does not descend from the artifact root")
        candidate = parent


def artifact_paths(root: pathlib.Path) -> dict[str, pathlib.Path]:
    return {name: root / relative for name, relative in RELATIVE_FILES.items()}


def artifact_dirs(root: pathlib.Path) -> dict[str, pathlib.Path]:
    return {name: root / relative for name, relative in RELATIVE_DIRS.items()}


def game_paths(game_dir: pathlib.Path) -> dict[str, pathlib.Path]:
    sdk_directory = game_dir / SDK_RELATIVE_DIRECTORY
    return {
        "game_exe": game_dir / GAME_EXE,
        "active_sdk": sdk_directory / ACTIVE_SDK,
        "renamed_emulator": sdk_directory / RENAMED_EMULATOR,
        "asan_runtime": sdk_directory / ASAN_RUNTIME,
    }


def observe_preexisting_asan_runtime(path: pathlib.Path) -> dict[str, Any]:
    if not path.exists():
        return {"present": False, "sha256": None, "byte_count": 0}
    if path.is_symlink() or not path.is_file():
        raise M6Error(f"pre-existing {ASAN_RUNTIME} is not a safe regular file")
    return {
        "present": True,
        "sha256": sha256_file(path),
        "byte_count": path.stat().st_size,
    }


def validated_preexisting_asan_runtime(state: dict[str, Any]) -> dict[str, Any]:
    value = state.get("preexisting_asan_runtime")
    if not isinstance(value, dict) or set(value) != {"present", "sha256", "byte_count"}:
        raise M6Error("controller state has invalid pre-existing ASan runtime metadata")
    present = value.get("present")
    sha = value.get("sha256")
    size = value.get("byte_count")
    if (not isinstance(present, bool) or not isinstance(size, int) or size < 0 or
            (present and (not isinstance(sha, str) or not re.fullmatch(
                r"[0-9A-F]{64}", sha) or size <= 0)) or
            (not present and (sha is not None or size != 0))):
        raise M6Error("controller state has invalid pre-existing ASan runtime metadata")
    return value


def atomic_write_bytes(path: pathlib.Path, content: bytes) -> None:
    if path.exists() and path.is_symlink():
        raise M6Error(f"refusing to replace symlink: {path}")
    if not path.parent.is_dir() or path.parent.is_symlink():
        raise M6Error(f"output parent is not a safe existing directory: {path.parent}")
    temporary: pathlib.Path | None = None
    try:
        with tempfile.NamedTemporaryFile(
                mode="wb", prefix=f".{path.name}.", suffix=".tmp",
                dir=path.parent, delete=False) as output:
            temporary = pathlib.Path(output.name)
            output.write(content)
            output.flush()
            os.fsync(output.fileno())
        os.replace(temporary, path)
        temporary = None
    finally:
        if temporary is not None:
            try:
                temporary.unlink()
            except FileNotFoundError:
                pass


def atomic_write_json(path: pathlib.Path, value: object) -> None:
    rendered = json.dumps(value, indent=2, sort_keys=True, ensure_ascii=False) + "\n"
    atomic_write_bytes(path, rendered.encode("utf-8"))


def atomic_copy_verified(source: pathlib.Path, destination: pathlib.Path,
                         expected: str) -> None:
    require_hash(source, expected, f"source {source.name}")
    if destination.exists() and destination.is_symlink():
        raise M6Error(f"refusing to replace symlink: {destination}")
    if not destination.parent.is_dir() or destination.parent.is_symlink():
        raise M6Error(f"destination parent is not a safe existing directory: {destination.parent}")
    temporary: pathlib.Path | None = None
    try:
        with source.open("rb") as incoming, tempfile.NamedTemporaryFile(
                mode="wb", prefix=f".{destination.name}.", suffix=".tmp",
                dir=destination.parent, delete=False) as outgoing:
            temporary = pathlib.Path(outgoing.name)
            shutil.copyfileobj(incoming, outgoing, 1024 * 1024)
            outgoing.flush()
            os.fsync(outgoing.fileno())
        require_hash(temporary, expected, f"temporary {destination.name}")
        os.replace(temporary, destination)
        temporary = None
        require_hash(destination, expected, f"installed {destination.name}")
    finally:
        if temporary is not None:
            try:
                temporary.unlink()
            except FileNotFoundError:
                pass


def atomic_remove_verified(path: pathlib.Path, expected: str) -> None:
    require_hash(path, expected, f"file before removal: {path.name}")
    quarantine = path.with_name(f".{path.name}.remove-{uuid.uuid4().hex}.tmp")
    os.replace(path, quarantine)
    try:
        require_hash(quarantine, expected, f"quarantined {path.name}")
        quarantine.unlink()
    except BaseException:
        if quarantine.exists() and not path.exists():
            try:
                os.replace(quarantine, path)
            except OSError:
                pass
        raise
    if path.exists() or quarantine.exists():
        raise M6Error(f"could not remove {path.name}")


def require_windows() -> None:
    if os.name != "nt":
        raise M6Error("the M6 controller is Windows-only")


def _windows_processes() -> list[dict[str, Any]]:
    require_windows()

    class PROCESSENTRY32W(ctypes.Structure):
        _fields_ = [
            ("dwSize", ctypes.c_ulong),
            ("cntUsage", ctypes.c_ulong),
            ("th32ProcessID", ctypes.c_ulong),
            ("th32DefaultHeapID", ctypes.c_void_p),
            ("th32ModuleID", ctypes.c_ulong),
            ("cntThreads", ctypes.c_ulong),
            ("th32ParentProcessID", ctypes.c_ulong),
            ("pcPriClassBase", ctypes.c_long),
            ("dwFlags", ctypes.c_ulong),
            ("szExeFile", ctypes.c_wchar * 260),
        ]

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    snapshot_fn = kernel32.CreateToolhelp32Snapshot
    snapshot_fn.argtypes = [ctypes.c_ulong, ctypes.c_ulong]
    snapshot_fn.restype = ctypes.c_void_p
    first = kernel32.Process32FirstW
    first.argtypes = [ctypes.c_void_p, ctypes.POINTER(PROCESSENTRY32W)]
    first.restype = ctypes.c_int
    next_process = kernel32.Process32NextW
    next_process.argtypes = [ctypes.c_void_p, ctypes.POINTER(PROCESSENTRY32W)]
    next_process.restype = ctypes.c_int
    close = kernel32.CloseHandle
    close.argtypes = [ctypes.c_void_p]

    snapshot = snapshot_fn(0x00000002, 0)
    if snapshot == ctypes.c_void_p(-1).value:
        raise M6Error(
            f"could not inspect processes (Windows error {ctypes.get_last_error()})")
    result: list[dict[str, Any]] = []
    try:
        entry = PROCESSENTRY32W()
        entry.dwSize = ctypes.sizeof(entry)
        if first(snapshot, ctypes.byref(entry)):
            while True:
                result.append({"pid": int(entry.th32ProcessID), "name": entry.szExeFile})
                if not next_process(snapshot, ctypes.byref(entry)):
                    break
    finally:
        close(snapshot)
    return result


def running_blocked_processes() -> list[dict[str, Any]]:
    return sorted(
        (process for process in _windows_processes()
         if str(process.get("name", "")).casefold() in BLOCKED_PROCESS_NAMES),
        key=lambda item: (str(item["name"]).casefold(), int(item["pid"])),
    )


def require_game_stopped() -> None:
    running = running_blocked_processes()
    if running:
        rendered = ", ".join(f"{item['name']} (PID {item['pid']})" for item in running)
        raise M6Error(f"refusing to modify the game SDK while RoR2 processes run: {rendered}")


def read_json(path: pathlib.Path, label: str, limit: int = 2 * 1024 * 1024) -> dict[str, Any]:
    if path.is_symlink() or not path.is_file():
        raise M6Error(f"{label} is not a regular non-symlink file")
    if path.stat().st_size > limit:
        raise M6Error(f"{label} exceeds its size limit")
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeError, json.JSONDecodeError) as error:
        raise M6Error(f"could not read valid {label}: {error}") from error
    if not isinstance(value, dict):
        raise M6Error(f"{label} must contain a JSON object")
    return value


def parse_ini(path: pathlib.Path, label: str) -> dict[str, str]:
    if path.is_symlink() or not path.is_file() or path.stat().st_size > 1024 * 1024:
        raise M6Error(f"{label} is not a bounded regular file")
    result: dict[str, str] = {}
    try:
        lines = path.read_text(encoding="utf-8").splitlines()
    except (OSError, UnicodeError) as error:
        raise M6Error(f"could not read {label}: {error}") from error
    for number, raw in enumerate(lines, 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if "=" not in line:
            raise M6Error(f"invalid {label} line {number}")
        key, value = (part.strip() for part in line.split("=", 1))
        if not key or not value or key in result:
            raise M6Error(f"invalid or duplicate {label} entry at line {number}")
        result[key] = value
    return result


def clean_ini_value(value: str, label: str) -> str:
    if not value or any(character in value for character in "\r\n\0"):
        raise M6Error(f"{label} is empty or contains an unsafe control character")
    return value


def _state_integrity_sha256(state: dict[str, Any]) -> str:
    unsigned = copy.deepcopy(state)
    unsigned.pop("integrity_sha256", None)
    return hashlib.sha256(canonical_bytes(unsigned)).hexdigest().upper()


def write_state(root: pathlib.Path, state: dict[str, Any], status: str) -> None:
    state["status"] = status
    state["updated_utc"] = utc_now()
    state["integrity_sha256"] = _state_integrity_sha256(state)
    atomic_write_json(root / STATE_NAME, state)


def _validate_label(value: str, label: str) -> str:
    if not LABEL_RE.fullmatch(value or ""):
        raise M6Error(
            f"{label} must be 1-64 ASCII letters, digits, periods, underscores, or hyphens")
    return value


def _validate_display(value: str, label: str) -> str:
    clean_ini_value(value, label)
    if len(value) > 64:
        raise M6Error(f"{label} must be at most 64 characters")
    return value


def _requested_prepare_options(args: argparse.Namespace, game_dir: pathlib.Path,
                               sources: dict[str, pathlib.Path]) -> dict[str, Any]:
    execution_profile = _validate_execution_profile(
        getattr(args, "execution_profile", ASAN_EXECUTION_PROFILE))
    if args.host_instance == args.client_instance:
        raise M6Error("host and client instance labels must be distinct")
    if not (1 <= args.discovery_first <= args.discovery_last <= 65535):
        raise M6Error("discovery port range is invalid")
    if not (0 <= args.client_delay_ms <= 600000):
        raise M6Error("client delay must be between 0 and 600000 milliseconds")
    if "-logfile" in args.game_args.casefold():
        raise M6Error("game_args must not override launcher-owned -logFile paths")
    if any(character in args.game_args for character in "\r\n\0"):
        raise M6Error("game_args contains an unsafe control character")
    return {
        "execution_profile": execution_profile,
        "run_label": _validate_label(args.run_label, "run label"),
        "host_instance": _validate_label(args.host_instance, "host instance"),
        "client_instance": _validate_label(args.client_instance, "client instance"),
        "host_display": _validate_display(args.host_display, "host display"),
        "client_display": _validate_display(args.client_display, "client display"),
        "discovery_first": args.discovery_first,
        "discovery_last": args.discovery_last,
        "client_delay_ms": args.client_delay_ms,
        "game_args": args.game_args,
        "game_dir": str(game_dir),
        "sources": {name: str(path) for name, path in sources.items()},
    }


def _render_role_config(instance: str, display: str, first_port: int,
                        last_port: int, logs: pathlib.Path) -> dict[str, Any]:
    return {
        "instance_name": instance,
        "display_name": display,
        "discovery_ports": [first_port, last_port],
        "enable_lan": True,
        "discovery_mode": "broadcast_and_loopback",
        "trace_level": "lifecycle",
        "trace_dir": str(logs),
    }


def _render_ini(options: dict[str, Any], root: pathlib.Path,
                game_dir: pathlib.Path) -> str:
    paths = artifact_paths(root)
    directories = artifact_dirs(root)
    game_exe = game_dir / GAME_EXE
    execution_profile = _validate_execution_profile(options["execution_profile"])
    release = execution_profile == RELEASE_EXECUTION_PROFILE
    settings = [
        ("mode", _launcher_mode(execution_profile)),
        # The direct mode still requires this syntactic key; the launcher does not use it.
        ("steam_exe", str(game_exe)),
        ("game_exe", str(game_exe)),
        ("game_dir", str(game_dir)),
        ("launch_manifest", str(paths["launch_manifest"])),
        ("run_id", options["run_label"]),
        ("host_instance", options["host_instance"]),
        ("client_instance", options["client_instance"]),
        ("host_proxy_log", str(paths["host_proxy_log"])),
        ("client_proxy_log", str(paths["client_proxy_log"])),
        ("host_unity_log", str(paths["host_unity_log"])),
        ("client_unity_log", str(paths["client_unity_log"])),
        ("host_data_dir", str(directories["host_profile"])),
        ("host_config", str(paths["host_config"])),
        ("host_run_dir", str(directories["host_run"])),
        ("host_display", options["host_display"]),
        ("client_data_dir", str(directories["client_profile"])),
        ("client_config", str(paths["client_config"])),
        ("client_run_dir", str(directories["client_run"])),
        ("client_display", options["client_display"]),
        ("client_delay_ms", str(options["client_delay_ms"])),
        ("game_args", options["game_args"]),
    ]
    exit_marker_settings = (
        [
            ("host_process_exit_marker", str(paths["host_process_exit_marker"])),
            ("client_process_exit_marker", str(paths["client_process_exit_marker"])),
        ]
        if release else
        [
            ("asan_runtime_path", str(game_paths(game_dir)["asan_runtime"])),
            ("host_asan_log_prefix", str(asan_log_prefix(root, "host"))),
            ("client_asan_log_prefix", str(asan_log_prefix(root, "client"))),
            ("host_asan_exit_marker", str(paths["host_asan_exit_marker"])),
            ("client_asan_exit_marker", str(paths["client_asan_exit_marker"])),
        ]
    )
    # Keep these adjacent to the role-specific output paths in the rendered
    # contract while ensuring Release mode has no ASan-only key at all.
    insertion = 12
    settings[insertion:insertion] = exit_marker_settings
    comment = (
        f"# {_launcher_mode(execution_profile)} launches the game EXE directly and appends -monitor 2.\n"
        "# The launcher creates one fresh identity key in memory and shares it with both roles.\n")
    return comment + "".join(
        f"{key}={clean_ini_value(str(value), key)}\n"
        for key, value in settings if key != "game_args" or str(value))


def _expected_ini(options: dict[str, Any], root: pathlib.Path,
                  game_dir: pathlib.Path) -> dict[str, str]:
    temporary = root / ".expected-ini-parser"
    del temporary
    result: dict[str, str] = {}
    for line in _render_ini(options, root, game_dir).splitlines():
        if line and not line.startswith("#"):
            key, value = line.split("=", 1)
            result[key] = value
    return result


def _validate_state(root_arg: pathlib.Path, game_dir_arg: pathlib.Path | None = None
                    ) -> tuple[pathlib.Path, pathlib.Path, dict[str, Any]]:
    root = require_absolute_directory(root_arg, "artifact root")
    state = read_json(root / STATE_NAME, "controller state")
    if state.get("schema_version") != SCHEMA_VERSION:
        raise M6Error("controller state has an unsupported schema")
    if (state.get("artifact_kind") != "ror2_m6_controller_state" or
            state.get("status") not in VALID_CONTROLLER_STATUSES):
        raise M6Error("controller state kind or status is invalid")
    if state.get("integrity_sha256") != _state_integrity_sha256(state):
        raise M6Error("controller state integrity check failed")
    if not same_path(pathlib.Path(str(state.get("artifact_root", ""))), root):
        raise M6Error("controller state is bound to a different artifact root")

    state_game = require_absolute_directory(
        pathlib.Path(str(state.get("game_dir", ""))), "state game directory")
    if game_dir_arg is not None:
        explicit_game = require_absolute_directory(game_dir_arg, "game directory")
        if not same_path(explicit_game, state_game):
            raise M6Error("explicit game directory does not match controller state")
    if is_within(root, state_game) or is_within(state_game, root):
        raise M6Error("artifact root and game directory must be disjoint")

    expected_game_paths = {name: str(path) for name, path in game_paths(state_game).items()}
    if state.get("game_paths") != expected_game_paths:
        raise M6Error("controller state game paths are not the exact pinned basenames")
    expected_artifact_paths = {name: str(path) for name, path in artifact_paths(root).items()}
    if state.get("artifact_paths") != expected_artifact_paths:
        raise M6Error("controller state workspace paths do not match the fixed layout")
    for name, path in artifact_paths(root).items():
        require_no_symlink_chain(path, root, f"artifact path {name}")
    for name, path in artifact_dirs(root).items():
        require_no_symlink_chain(path, root, f"artifact directory {name}")
        if not path.is_dir() or path.is_symlink():
            raise M6Error(f"artifact directory is missing or unsafe: {name}")

    options = state.get("prepare_options")
    if not isinstance(options, dict):
        raise M6Error("controller state has no valid prepare options")
    execution_profile = _state_execution_profile(state)
    release = execution_profile == RELEASE_EXECUTION_PROFILE
    pins = expected_hashes(execution_profile)
    if state.get("expected_sha256") != pins:
        raise M6Error("controller state hash pins do not match this controller")
    sources_value = state.get("sources")
    expected_source_names = {"launcher", "proxy", "emulator"}
    if not release:
        expected_source_names.add("asan_runtime")
    if (not isinstance(sources_value, dict) or
            set(sources_value) != expected_source_names):
        raise M6Error("controller state source map is invalid")
    sources = {
        name: require_absolute_file(pathlib.Path(str(value)), f"{name} source")
        for name, value in sources_value.items()
    }
    for name, path in sources.items():
        if is_within(path, state_game) or is_within(path, root):
            raise M6Error(f"{name} source must remain outside game and artifact directories")
        require_hash(path, pins[name], f"{name} source")
    if sources["launcher"].stat().st_size != EXPECTED_LAUNCHER_BYTE_COUNT:
        raise M6Error("launcher source does not match the fixed byte count")

    baseline = validated_preexisting_asan_runtime(state)
    recovery_runtime = artifact_paths(root)["recovery_asan_runtime"]
    if baseline["present"] and not release:
        require_hash(
            recovery_runtime, str(baseline["sha256"]),
            "preserved pre-existing ASan runtime")
        if recovery_runtime.stat().st_size != baseline["byte_count"]:
            raise M6Error("preserved pre-existing ASan runtime size changed")
    elif recovery_runtime.exists():
        raise M6Error("unexpected ASan runtime recovery file for an absent baseline")

    bindings = state.get("bindings")
    if not isinstance(bindings, dict):
        raise M6Error("controller state has no artifact bindings")
    bound_files = {
        "launcher": artifact_paths(root)["launcher"],
        "launcher_ini": artifact_paths(root)["launcher_ini"],
        "capture_plan": artifact_paths(root)["capture_plan"],
        "host_config": artifact_paths(root)["host_config"],
        "client_config": artifact_paths(root)["client_config"],
    }
    for name, path in bound_files.items():
        if path.is_symlink() or not path.is_file():
            raise M6Error(f"bound artifact is missing or unsafe: {name}")
        if bindings.get(name) != sha256_file(path):
            raise M6Error(f"bound artifact changed after prepare: {name}")
    if bindings.get("launcher") != pins["launcher"]:
        raise M6Error("copied launcher does not match the fixed launcher hash")
    if (artifact_paths(root)["launcher"].stat().st_size !=
            EXPECTED_LAUNCHER_BYTE_COUNT):
        raise M6Error("copied launcher does not match the fixed byte count")
    expected_runtime_binding = (
        baseline["sha256"] if baseline["present"] and not release else None)
    if bindings.get("recovery_asan_runtime") != expected_runtime_binding:
        raise M6Error("ASan runtime recovery binding changed after prepare")

    ini = parse_ini(artifact_paths(root)["launcher_ini"], "launcher INI")
    if ini != _expected_ini(options, root, state_game):
        raise M6Error("launcher INI semantics do not match the bound prepare options")
    if any("IDENTITY_KEY" in key.upper() for key in ini):
        raise M6Error("launcher INI must not persist a proxy identity key")

    for role in ("host", "client"):
        config = read_json(artifact_paths(root)[f"{role}_config"], f"{role} config")
        expected_config = _render_role_config(
            str(options[f"{role}_instance"]), str(options[f"{role}_display"]),
            int(options["discovery_first"]), int(options["discovery_last"]),
            artifact_dirs(root)[f"{role}_logs"],
        )
        if config != expected_config:
            raise M6Error(f"{role} config does not match the bound prepare options")

    plan = read_json(artifact_paths(root)["capture_plan"], "capture plan")
    if (plan.get("schema_version") != SCHEMA_VERSION or
            plan.get("artifact_kind") != "ror2_m6_capture_plan" or
            plan.get("mode") != _launcher_mode(execution_profile) or
            plan.get("execution_profile") != execution_profile or
            plan.get("expected_sha256") != pins or
            plan.get("prepare_options") != options or
            plan.get("preexisting_asan_runtime") != baseline or
            plan.get("artifact_paths") != expected_artifact_paths or
            plan.get("game_paths") != expected_game_paths):
        raise M6Error("capture plan does not match controller state and fixed M6 layout")
    return root, state_game, state


def _observe_game(game_dir: pathlib.Path, root: pathlib.Path,
                  baseline: dict[str, Any],
                  execution_profile: str = ASAN_EXECUTION_PROFILE) -> dict[str, Any]:
    profile = _validate_execution_profile(execution_profile)
    release = profile == RELEASE_EXECUTION_PROFILE
    paths = game_paths(game_dir)
    artifacts = artifact_paths(root)
    recovery = artifacts["recovery_sdk"]
    recovery_runtime = artifacts["recovery_asan_runtime"]
    observed_paths = {
        "active_sdk": paths["active_sdk"],
        "renamed_emulator": paths["renamed_emulator"],
        "asan_runtime": paths["asan_runtime"],
        "recovery_sdk": recovery,
        "recovery_asan_runtime": recovery_runtime,
    }
    unsafe_paths = sorted(
        name for name, path in observed_paths.items()
        if path.is_symlink() or (path.exists() and not path.is_file()))
    observed = {name: hash_if_file(path) for name, path in observed_paths.items()}
    pins = expected_hashes(profile)
    baseline = validated_preexisting_asan_runtime(
        {"preexisting_asan_runtime": baseline})
    baseline_hash = baseline["sha256"] if baseline["present"] else None
    runtime_is_baseline = observed["asan_runtime"] == baseline_hash
    expected_recovery_runtime_hash = (
        None if release else baseline_hash)
    recovery_runtime_is_baseline = (
        observed["recovery_asan_runtime"] == expected_recovery_runtime_hash)
    if unsafe_paths:
        condition = "inconsistent"
    elif (observed["active_sdk"] == pins["proxy"] and
            observed["renamed_emulator"] == pins["emulator"] and
            observed["asan_runtime"] == (
                baseline_hash if release else pins["asan_runtime"]) and
            observed["recovery_sdk"] == pins["genuine"] and
            recovery_runtime_is_baseline):
        condition = "deployed"
    elif (observed["active_sdk"] == pins["genuine"] and
          observed["renamed_emulator"] is None and
          observed["recovery_sdk"] == pins["genuine"] and
          runtime_is_baseline and recovery_runtime_is_baseline):
        condition = "restored"
    elif (observed["active_sdk"] == pins["genuine"] and
          observed["renamed_emulator"] is None and
          observed["recovery_sdk"] is None and
          runtime_is_baseline and recovery_runtime_is_baseline):
        condition = "prepared"
    else:
        condition = "inconsistent"
    return {
        "condition": condition,
        "observed_sha256": observed,
        "unsafe_paths": unsafe_paths,
    }


def _require_fresh_outputs(
        root: pathlib.Path,
        execution_profile: str = ASAN_EXECUTION_PROFILE) -> None:
    paths = artifact_paths(root)
    for key in _fresh_output_keys(execution_profile):
        if paths[key].exists():
            raise M6Error(f"launcher output is not fresh: {paths[key]}")
    for role in ("host", "client"):
        run_dir = artifact_dirs(root)[f"{role}_run"]
        if any(run_dir.iterdir()):
            raise M6Error(f"{role} run directory is not fresh")
        detector_dir = artifact_dirs(root)[f"{role}_detector"]
        if any(detector_dir.iterdir()):
            raise M6Error(f"{role} detector directory is not fresh")


def _restore_asan_runtime(game: dict[str, pathlib.Path],
                          paths: dict[str, pathlib.Path],
                          baseline: dict[str, Any],
                          execution_profile: str = ASAN_EXECUTION_PROFILE) -> None:
    """Restore exactly the ASan-runtime state observed before prepare."""
    runtime = game["asan_runtime"]
    if _validate_execution_profile(execution_profile) == RELEASE_EXECUTION_PROFILE:
        observed = hash_if_file(runtime)
        expected = baseline["sha256"] if baseline["present"] else None
        if observed != expected:
            raise M6Error(
                "Release profile never mutates the ASan runtime; its baseline changed")
        return
    if baseline["present"]:
        atomic_copy_verified(
            paths["recovery_asan_runtime"], runtime, str(baseline["sha256"]))
        if runtime.stat().st_size != baseline["byte_count"]:
            raise M6Error("restored pre-existing ASan runtime size changed")
    elif runtime.exists():
        atomic_remove_verified(
            runtime, expected_hashes(ASAN_EXECUTION_PROFILE)["asan_runtime"])


def command_prepare(args: argparse.Namespace) -> dict[str, Any]:
    require_windows()
    root_arg = pathlib.Path(args.artifact_root)
    if not root_arg.is_absolute():
        raise M6Error("artifact root must be absolute")
    game_dir = require_absolute_directory(pathlib.Path(args.game_dir), "game directory")
    game = game_paths(game_dir)
    require_absolute_file(game["game_exe"], "game executable")
    active = require_absolute_file(game["active_sdk"], "active genuine SDK")
    execution_profile = _validate_execution_profile(
        getattr(args, "execution_profile", ASAN_EXECUTION_PROFILE))
    release = execution_profile == RELEASE_EXECUTION_PROFILE
    pins = expected_hashes(execution_profile)
    require_hash(active, pins["genuine"], "active genuine SDK")
    if game["renamed_emulator"].exists():
        raise M6Error(
            f"{RENAMED_EMULATOR} already exists; restore or inspect the game directory first")
    baseline = observe_preexisting_asan_runtime(game["asan_runtime"])

    sources = {
        "launcher": require_absolute_file(pathlib.Path(args.launcher), "launcher source"),
        "proxy": require_absolute_file(pathlib.Path(args.proxy), "proxy source"),
        "emulator": require_absolute_file(pathlib.Path(args.emulator), "emulator source"),
    }
    asan_runtime_arg = getattr(args, "asan_runtime", None)
    if release:
        if asan_runtime_arg:
            raise M6Error(
                "Release execution profile forbids --asan-runtime; it deploys no detector")
    else:
        if not asan_runtime_arg:
            raise M6Error("ASan execution profile requires --asan-runtime")
        sources["asan_runtime"] = require_absolute_file(
            pathlib.Path(str(asan_runtime_arg)), "ASan runtime source")
    for name, source in sources.items():
        require_hash(source, pins[name], f"{name} source")
        if is_within(source, game_dir):
            raise M6Error(f"{name} source must be outside the game directory")
    if sources["launcher"].stat().st_size != EXPECTED_LAUNCHER_BYTE_COUNT:
        raise M6Error("launcher source does not match the fixed byte count")
    options = _requested_prepare_options(args, game_dir, sources)

    if root_arg.exists() and (root_arg / STATE_NAME).is_file():
        root, _, state = _validate_state(root_arg, game_dir)
        if state.get("prepare_options") != options:
            raise M6Error("existing prepared artifact root has different options")
        return {
            "ok": True, "status": state["status"], "already_prepared": True,
            "artifact_root": str(root), "launcher": state["artifact_paths"]["launcher"],
        }
    if root_arg.exists():
        if root_arg.is_symlink() or not root_arg.is_dir() or any(root_arg.iterdir()):
            raise M6Error("artifact root must not exist or must be an empty non-symlink directory")
        root = root_arg.resolve(strict=True)
    else:
        parent = require_absolute_directory(root_arg.parent, "artifact root parent")
        root_arg.mkdir()
        root = root_arg.resolve(strict=True)
        if not same_path(root.parent, parent):
            raise M6Error("artifact root resolved under an unexpected parent")
    if is_within(root, game_dir) or is_within(game_dir, root):
        raise M6Error("artifact root and game directory must be disjoint")
    for name, source in sources.items():
        if is_within(source, root):
            raise M6Error(f"{name} source must be outside the artifact root")

    directories = artifact_dirs(root)
    for directory in directories.values():
        directory.mkdir(parents=True, exist_ok=False)
    paths = artifact_paths(root)
    atomic_copy_verified(sources["launcher"], paths["launcher"], pins["launcher"])
    if baseline["present"] and not release:
        atomic_copy_verified(
            game["asan_runtime"], paths["recovery_asan_runtime"],
            str(baseline["sha256"]))
    atomic_write_json(paths["host_config"], _render_role_config(
        options["host_instance"], options["host_display"], options["discovery_first"],
        options["discovery_last"], directories["host_logs"]))
    atomic_write_json(paths["client_config"], _render_role_config(
        options["client_instance"], options["client_display"], options["discovery_first"],
        options["discovery_last"], directories["client_logs"]))
    atomic_write_bytes(paths["launcher_ini"], _render_ini(options, root, game_dir).encode("utf-8"))

    artifact_map = {name: str(path) for name, path in paths.items()}
    game_map = {name: str(path) for name, path in game.items()}
    plan = {
        "schema_version": SCHEMA_VERSION,
        "artifact_kind": "ror2_m6_capture_plan",
        "created_utc": utc_now(),
        "mode": _launcher_mode(execution_profile),
        "execution_profile": execution_profile,
        "prepare_options": options,
        "expected_sha256": pins,
        "preexisting_asan_runtime": baseline,
        "artifact_paths": artifact_map,
        "game_paths": game_map,
        "launcher_contract": {
            "launcher_binary": {
                "sha256": pins["launcher"],
                "byte_count": EXPECTED_LAUNCHER_BYTE_COUNT,
            },
            "direct_game_executable": str(game["game_exe"]),
            "proxy_trace_scope": "complete_api_stream_with_tick_order",
            "proxy_record_append": "immediate_complete_writefile",
            "proxy_ordinary_hard_flush": "shared_bounded_cadence",
            "proxy_hard_flush_interval_ms": 1000,
            "proxy_immediate_hard_flush_boundaries": [
                "EOS_Initialize",
                "genuine_dll_load_or_proxy_error",
                "EOS_Platform_Release_call_and_return",
                "EOS_Shutdown_call_and_return",
            ],
            "emulator_trace_level": "lifecycle",
            "crossplay_backend": "EOS",
            "crossplay_forced": True,
            "exact_crossplay_argument": "--enableCrossplay",
            "rejected_crossplay_override_arguments": [
                "--enableCrossplay", "--disableCrossplay",
            ],
            "secondary_monitor": 2,
            "secondary_monitor_enforced_by_launcher_mode": True,
            "monitor_argument": "-monitor 2",
            "rejected_monitor_override_argument": "-monitor",
            "rejected_window_override_arguments": [
                "-screen-fullscreen", "-screen-width", "-screen-height",
            ],
            "configured_game_arguments": options["game_args"],
            "owned_game_arguments": OWNED_GAME_ARGS,
            "effective_game_argument_construction": {
                "configured_processing": (
                    "CommandLineToArgvW_then_windows_safe_argv_reserialization"),
                "owned_tail": OWNED_GAME_ARGS,
            },
            "owned_argument_override_matching": "complete_token_case_insensitive",
            "windowed_game_arguments": OWNED_GAME_ARGS,
            "dpi_awareness": "PerMonitorV2_required",
            "secondary_monitor_requirement": "exactly_one_enabled_non_primary",
            "window_maintenance": {
                "activation": "non_activating",
                "positioning": "synchronous",
                "outer_size": "dpi_aware_for_exact_1280x720_client",
                "exact_match_fast_path": "read_only_no_window_messages",
            },
            "final_window_verification": {
                "timing": "before_launched_manifest",
                "shared_readiness_deadline_ms": 300000,
                "poll_interval_ms": 1000,
                "window_rediscovery": "both_roles_every_poll",
                "success_condition": "both_exact_contracts_in_same_poll",
                "process_exit_or_image_mismatch": "immediate_failure",
                "retained_process_handle_active": True,
                "process_image_matches_requested_executable": True,
                "current_visible_top_level_hwnd_required": True,
                "exact_client_size": {"width": 1280, "height": 720},
                "both_client_corners_inside_selected_rcWork": True,
                "MonitorFromWindow_matches_selected_HMONITOR": True,
            },
            "failed_launch_manifest": {
                "schema_version": 3 if release else 2,
                "field_set": [
                    "schema_version", "status", "mode", "utc_unix_ms",
                    "host_pid", "client_pid", "error",
                ] + ([
                    "execution_profile", "detector_contract",
                    "memory_safety_contract", "asan_runtime_required",
                    "asan_options_injected", "host_asan_dynamic_runtime_loaded",
                    "client_asan_dynamic_runtime_loaded",
                ] if release else []),
                "prelaunch_pids": "both_zero",
                "post_creation_geometry_failure_pids": (
                    "both_distinct_launcher_owned_uint32_process_ids"),
                "semantic_claim": "diagnostic_only",
            },
            "ui_capture_client_size": {"width": 1280, "height": 720},
            "ui_screenshot_directory": str(directories["ui"]),
            "ui_screenshot_name_pattern": UI_SCREENSHOT_RE.pattern,
            "ui_screenshot_validation": {
                "media_type": "image/png",
                "png_signature_required": True,
                "first_chunk": "13_byte_IHDR",
                "all_chunk_crc_required": True,
                "exact_pixel_dimensions": {
                    "width": UI_SCREENSHOT_WIDTH,
                    "height": UI_SCREENSHOT_HEIGHT,
                },
                "max_file_bytes": UI_SCREENSHOT_MAX_FILE_BYTES,
                "max_file_count": UI_SCREENSHOT_MAX_COUNT,
                "max_aggregate_bytes": UI_SCREENSHOT_MAX_TOTAL_BYTES,
                "validation_scope": "png_structure_crc_and_dimensions_only",
                "semantic_state_claim": "none",
            },
            "role_window_captions": {
                "host": "Risk of Rain 2 [HOST]",
                "client": "Risk of Rain 2 [CLIENT]",
            },
            "dual_window_placement": {
                "monitor": 2,
                "host": "left",
                "client": "right",
                "overlap_allowed_but_focused_target_must_be_unoccluded": True,
                "captions_and_placement_reapplied_after_startup_settle": True,
                "pid_targeted_control_focuses_selected_role": True,
            },
            "shared_proxy_run_label": options["run_label"],
            "proxy_identity_key": "fresh_256_bit_key_generated_and_held_in_launcher_memory_only",
            "distinct_role_paths_and_labels": True,
            "fresh_output_files_required": True,
            "asan_detector": ({
                "detector_contract": "asan_dynamic_native_log_v1",
                "launch_manifest_schema_version": 2,
                "process_exit_marker_schema_version": 2,
                "instrumented_emulator_sha256": pins["emulator"],
                "runtime_basename": ASAN_RUNTIME,
                "runtime_sha256": pins["asan_runtime"],
                "runtime_path": str(game["asan_runtime"]),
                "runtime_loaded_verification": (
                    "exact_process_module_path_before_launched_manifest"),
                "host_log_prefix": str(asan_log_prefix(root, "host")),
                "client_log_prefix": str(asan_log_prefix(root, "client")),
                "host_options": build_asan_options(asan_log_prefix(root, "host")),
                "client_options": build_asan_options(asan_log_prefix(root, "client")),
                "native_log_filename": "asan.<decimal_process_id>",
                "native_log_required_initialization_marker_count": 1,
                "native_log_required_finding_marker_count": 0,
                "native_log_max_bytes": ASAN_LOG_MAX_BYTES,
                "process_exit_monitor": "launcher_retained_process_handles",
                "host_exit_marker": str(paths["host_asan_exit_marker"]),
                "client_exit_marker": str(paths["client_asan_exit_marker"]),
                "preexisting_runtime": baseline,
            } if not release else None),
        },
        "definition_of_done": {
            "status": "unproven",
            "reason": "Preparation does not launch RoR2 or inspect its UI or runtime semantics.",
        },
    }
    if release:
        launcher_contract = plan["launcher_contract"]
        launcher_contract.pop("asan_detector")
        launcher_contract.update({
            "execution_profile": RELEASE_EXECUTION_PROFILE,
            "detector_contract": RELEASE_DETECTOR_CONTRACT,
            "memory_safety_contract": RELEASE_MEMORY_SAFETY_CONTRACT,
            "asan_runtime_required": False,
            "asan_options_injected": False,
            "asan_dynamic_runtime_loaded_required": False,
            "process_exit": {
                "marker_schema_version": 3,
                "monitor": "launcher_retained_process_handles",
                "host_marker": str(paths["host_process_exit_marker"]),
                "client_marker": str(paths["client_process_exit_marker"]),
                "detector_semantic_claim": "none",
            },
        })
    else:
        plan["launcher_contract"]["execution_profile"] = ASAN_EXECUTION_PROFILE
    atomic_write_json(paths["capture_plan"], plan)
    bindings = {
        "launcher": sha256_file(paths["launcher"]),
        "launcher_ini": sha256_file(paths["launcher_ini"]),
        "capture_plan": sha256_file(paths["capture_plan"]),
        "host_config": sha256_file(paths["host_config"]),
        "client_config": sha256_file(paths["client_config"]),
        "recovery_asan_runtime": (
            sha256_file(paths["recovery_asan_runtime"])
            if baseline["present"] and not release else None),
    }
    state = {
        "schema_version": SCHEMA_VERSION,
        "artifact_kind": "ror2_m6_controller_state",
        "artifact_root": str(root),
        "game_dir": str(game_dir),
        "game_paths": game_map,
        "artifact_paths": artifact_map,
        "sources": {name: str(path) for name, path in sources.items()},
        "expected_sha256": pins,
        "preexisting_asan_runtime": baseline,
        "prepare_options": options,
        "bindings": bindings,
        "created_utc": utc_now(),
    }
    write_state(root, state, "prepared")
    _validate_state(root, game_dir)
    _require_fresh_outputs(root, execution_profile)
    return {
        "ok": True, "status": "prepared", "already_prepared": False,
        "artifact_root": str(root), "launcher": str(paths["launcher"]),
        "launcher_ini": str(paths["launcher_ini"]), "capture_plan": str(paths["capture_plan"]),
    }


def command_deploy(args: argparse.Namespace) -> dict[str, Any]:
    require_windows()
    require_game_stopped()
    root, game_dir, state = _validate_state(
        pathlib.Path(args.artifact_root), pathlib.Path(args.game_dir))
    execution_profile = _state_execution_profile(state)
    release = execution_profile == RELEASE_EXECUTION_PROFILE
    baseline = validated_preexisting_asan_runtime(state)
    observation = _observe_game(game_dir, root, baseline, execution_profile)
    if observation["condition"] == "deployed":
        if state["status"] not in {"deployed", "deploying"}:
            raise M6Error("game files are deployed but controller state does not permit deployment")
        if state["status"] == "deploying":
            write_state(root, state, "deployed")
        return {"ok": True, "status": "deployed", "already_deployed": True,
                **observation}
    if state["status"] not in {"prepared", "deploying"}:
        raise M6Error(f"cannot deploy from controller status {state['status']!r}")
    if observation["condition"] not in {"prepared", "restored"}:
        raise M6Error("game SDK layout is not a clean genuine baseline")
    _require_fresh_outputs(root, execution_profile)

    pins = expected_hashes(execution_profile)
    game = game_paths(game_dir)
    paths = artifact_paths(root)
    sources = {name: pathlib.Path(value) for name, value in state["sources"].items()}
    if paths["recovery_sdk"].exists():
        require_hash(paths["recovery_sdk"], pins["genuine"], "preserved recovery SDK")
    else:
        atomic_copy_verified(game["active_sdk"], paths["recovery_sdk"], pins["genuine"])
    write_state(root, state, "deploying")
    try:
        atomic_copy_verified(
            sources["emulator"], game["renamed_emulator"], pins["emulator"])
        if not release:
            atomic_copy_verified(
                sources["asan_runtime"], game["asan_runtime"], pins["asan_runtime"])
        atomic_copy_verified(sources["proxy"], game["active_sdk"], pins["proxy"])
        require_hash(paths["recovery_sdk"], pins["genuine"], "post-deploy recovery SDK")
        require_hash(game["renamed_emulator"], pins["emulator"], "post-deploy emulator")
        if not release:
            require_hash(
                game["asan_runtime"], pins["asan_runtime"],
                "post-deploy ASan runtime")
        elif hash_if_file(game["asan_runtime"]) != (
                baseline["sha256"] if baseline["present"] else None):
            raise M6Error("Release deployment changed the ASan runtime baseline")
        require_hash(game["active_sdk"], pins["proxy"], "post-deploy proxy")
    except BaseException as deployment_error:
        rollback_error: BaseException | None = None
        try:
            atomic_copy_verified(
                paths["recovery_sdk"], game["active_sdk"], pins["genuine"])
            if game["renamed_emulator"].exists():
                atomic_remove_verified(game["renamed_emulator"], pins["emulator"])
            _restore_asan_runtime(game, paths, baseline, execution_profile)
            state["last_error"] = f"deployment rolled back: {deployment_error}"
            write_state(root, state, "prepared")
        except BaseException as error:
            rollback_error = error
            state["last_error"] = (
                f"deployment failed: {deployment_error}; rollback failed: {rollback_error}")
            try:
                write_state(root, state, "recovery_required")
            except BaseException:
                pass
        if rollback_error is not None:
            raise M6Error(
                f"deployment failed ({deployment_error}); rollback also failed ({rollback_error})")
        raise M6Error(f"deployment failed and was rolled back: {deployment_error}")

    state.pop("last_error", None)
    write_state(root, state, "deployed")
    observation = _observe_game(game_dir, root, baseline, execution_profile)
    if observation["condition"] != "deployed":
        raise M6Error("post-deploy verification did not observe the exact pinned layout")
    return {"ok": True, "status": "deployed", "already_deployed": False,
            **observation}


def command_restore(args: argparse.Namespace) -> dict[str, Any]:
    require_windows()
    require_game_stopped()
    root, game_dir, state = _validate_state(
        pathlib.Path(args.artifact_root), pathlib.Path(args.game_dir))
    execution_profile = _state_execution_profile(state)
    release = execution_profile == RELEASE_EXECUTION_PROFILE
    pins = expected_hashes(execution_profile)
    game = game_paths(game_dir)
    paths = artifact_paths(root)
    recovery = paths["recovery_sdk"]
    baseline = validated_preexisting_asan_runtime(state)
    require_hash(recovery, pins["genuine"], "preserved recovery SDK")
    observation = _observe_game(game_dir, root, baseline, execution_profile)
    if observation["condition"] == "restored":
        if state["status"] in {"restored", "finalized"}:
            return {"ok": True, "status": state["status"], "already_restored": True,
                    **observation}
        write_state(root, state, "restored")
        return {"ok": True, "status": "restored", "already_restored": True,
                **observation}

    active_hash = observation["observed_sha256"]["active_sdk"]
    renamed_hash = observation["observed_sha256"]["renamed_emulator"]
    runtime_hash = observation["observed_sha256"]["asan_runtime"]
    baseline_hash = baseline["sha256"] if baseline["present"] else None
    if active_hash not in {pins["proxy"], pins["genuine"]}:
        raise M6Error("active SDK is neither the pinned proxy nor pinned genuine SDK")
    if renamed_hash not in {pins["emulator"], None}:
        raise M6Error("renamed emulator has an unexpected hash; refusing to remove it")
    allowed_runtime_hashes = ({baseline_hash} if release else
                              {pins["asan_runtime"], baseline_hash})
    if runtime_hash not in allowed_runtime_hashes:
        if release:
            raise M6Error(
                "Release profile ASan runtime changed from its pre-existing baseline")
        raise M6Error(
            "ASan runtime is neither the pinned detector nor pre-existing baseline")
    if (active_hash == pins["genuine"] and renamed_hash is None and
            runtime_hash == baseline_hash):
        raise M6Error("restore classification is inconsistent")

    write_state(root, state, "restoring")
    try:
        if active_hash != pins["genuine"]:
            atomic_copy_verified(recovery, game["active_sdk"], pins["genuine"])
        if game["renamed_emulator"].exists():
            atomic_remove_verified(game["renamed_emulator"], pins["emulator"])
        _restore_asan_runtime(game, paths, baseline, execution_profile)
        require_hash(game["active_sdk"], pins["genuine"], "restored active SDK")
        require_hash(recovery, pins["genuine"], "preserved recovery SDK")
        if game["renamed_emulator"].exists():
            raise M6Error("renamed emulator remains after restore")
        restored_runtime_hash = hash_if_file(game["asan_runtime"])
        if restored_runtime_hash != baseline_hash:
            raise M6Error("ASan runtime baseline was not restored exactly")
    except BaseException as error:
        state["last_error"] = f"restore requires inspection: {error}"
        try:
            write_state(root, state, "recovery_required")
        except BaseException:
            pass
        raise M6Error(f"restore failed closed: {error}")
    state.pop("last_error", None)
    write_state(root, state, "restored")
    observation = _observe_game(game_dir, root, baseline, execution_profile)
    if observation["condition"] != "restored":
        raise M6Error("post-restore verification did not observe the exact genuine layout")
    return {"ok": True, "status": "restored", "already_restored": False,
            **observation}


def _output_presence(
        root: pathlib.Path,
        execution_profile: str = ASAN_EXECUTION_PROFILE) -> dict[str, bool]:
    paths = artifact_paths(root)
    result = {key: paths[key].is_file() and not paths[key].is_symlink()
              for key in _fresh_output_keys(execution_profile)}
    for role in ("host", "client"):
        run = artifact_dirs(root)[f"{role}_run"]
        result[f"{role}_runtime"] = (run / "runtime.json").is_file()
        result[f"{role}_trace"] = (run / "trace.jsonl").is_file()
    return result


def command_status(args: argparse.Namespace) -> dict[str, Any]:
    require_windows()
    explicit_game = pathlib.Path(args.game_dir) if args.game_dir else None
    root, game_dir, state = _validate_state(pathlib.Path(args.artifact_root), explicit_game)
    execution_profile = _state_execution_profile(state)
    observation = _observe_game(
        game_dir, root, validated_preexisting_asan_runtime(state), execution_profile)
    phase = "finalized" if state["status"] == "finalized" else observation["condition"]
    expected_ok = args.expect == "any" or phase == args.expect
    blocked = running_blocked_processes()
    final_manifest_valid: bool | None = None
    if state["status"] == "finalized":
        final_manifest_valid = (
            isinstance(state.get("final_manifest_sha256"), str) and
            hash_if_file(artifact_paths(root)["final_manifest"]) ==
            state.get("final_manifest_sha256"))
    return {
        "ok": bool(expected_ok and observation["condition"] != "inconsistent" and
                   final_manifest_valid is not False),
        "expected": args.expect,
        "phase": phase,
        "controller_status": state["status"],
        "safe_to_deploy_or_restore": not blocked,
        "blocked_processes": blocked,
        "bindings_verified": True,
        "final_manifest_valid": final_manifest_valid,
        "execution_profile": execution_profile,
        "outputs_present": _output_presence(root, execution_profile),
        **observation,
    }


def _parse_decimal_field(values: dict[str, str], key: str, minimum: int,
                         maximum: int, label: str) -> int:
    raw = values.get(key)
    if raw is None or not raw.isdecimal():
        raise M6Error(f"{label} has invalid {key}")
    value = int(raw)
    if not minimum <= value <= maximum:
        raise M6Error(f"{label} has out-of-range {key}")
    return value


def _parse_exit_marker(path: pathlib.Path, role: str, pid: int,
                       root: pathlib.Path, game_dir: pathlib.Path
                       ) -> dict[str, Any] | None:
    if not path.exists():
        return None
    label = f"{role} ASan process-exit marker"
    values = parse_ini(path, label)
    expected_keys = {
        "schema_version", "status", "role", "pid", "exit_code", "utc_unix_ms",
        "detector_contract", "process_exit_observed",
        "process_handle_retained_until_exit", "asan_runtime_path",
        "asan_log_prefix", "asan_log_file", "asan_log_path", "asan_log_size_bytes",
        "asan_init_marker_count", "asan_finding_marker_count", "asan_options",
    }
    if set(values) != expected_keys:
        raise M6Error(f"{label} has an unexpected field set")
    if values["schema_version"] != "2" or values["role"] != role:
        raise M6Error(f"{label} has invalid schema or role")
    if (values["detector_contract"] != "asan_dynamic_native_log_v1" or
            values["process_exit_observed"] != "1" or
            values["process_handle_retained_until_exit"] != "1"):
        raise M6Error(f"{label} has an invalid detector or process-handle contract")
    if not same_path(
            pathlib.Path(values["asan_runtime_path"]),
            game_paths(game_dir)["asan_runtime"]):
        raise M6Error(f"{label} ASan runtime path is not the pinned game path")
    marker_pid = _parse_decimal_field(values, "pid", 1, 0xFFFFFFFF, label)
    if marker_pid != pid:
        raise M6Error(f"{label} PID does not match the launch manifest")
    exit_code = _parse_decimal_field(values, "exit_code", 0, 0xFFFFFFFF, label)
    expected_status = "clean_exit" if exit_code == 0 else "nonzero_exit"
    if values["status"] != expected_status:
        raise M6Error(f"{label} status does not match its exit code")
    _parse_decimal_field(values, "utc_unix_ms", 1, 0x7FFFFFFFFFFFFFFF, label)
    prefix = asan_log_prefix(root, role)
    if not same_path(pathlib.Path(values["asan_log_prefix"]), prefix):
        raise M6Error(f"{label} log prefix does not match the bound role directory")
    expected_log_name = f"asan.{pid}"
    if values["asan_log_file"] != expected_log_name:
        raise M6Error(f"{label} log filename does not match the process PID")
    expected_log_path = prefix.parent / expected_log_name
    if not same_path(pathlib.Path(values["asan_log_path"]), expected_log_path):
        raise M6Error(f"{label} native log path does not match the process PID")
    log_size = _parse_decimal_field(
        values, "asan_log_size_bytes", 1, ASAN_LOG_MAX_BYTES, label)
    if (expected_log_path.is_symlink() or not expected_log_path.is_file() or
            expected_log_path.stat().st_size != log_size):
        raise M6Error(f"{label} native log size does not match its direct regular file")
    if (values["asan_init_marker_count"] != "1" or
            values["asan_finding_marker_count"] != "0"):
        raise M6Error(f"{label} does not attest one initialization and zero finding markers")
    if values["asan_options"] != build_asan_options(prefix):
        raise M6Error(f"{label} ASAN_OPTIONS do not match the pinned detector contract")
    return {
        "fields": values,
        "pid": marker_pid,
        "exit_code": exit_code,
        "clean_exit": exit_code == 0,
        "native_log_size_bytes": log_size,
        "native_log_relative_path": (
            artifact_dirs(root)[f"{role}_detector"] / expected_log_name
        ).relative_to(root).as_posix(),
    }


def _parse_release_exit_marker(path: pathlib.Path, role: str, pid: int,
                               game_dir: pathlib.Path) -> dict[str, Any] | None:
    if not path.exists():
        return None
    label = f"{role} Release process-exit marker"
    values = parse_ini(path, label)
    expected_keys = {
        "schema_version", "status", "role", "pid", "exit_code", "utc_unix_ms",
        "execution_profile", "detector_contract", "memory_safety_contract",
        "process_exit_observed", "process_handle_retained_until_exit",
        "process_image_verified_at_launch", "asan_dynamic_runtime_loaded",
        "asan_options_injected", "process_image",
    }
    if set(values) != expected_keys:
        raise M6Error(f"{label} has an unexpected field set")
    if (values["schema_version"] != "3" or values["role"] != role or
            values["execution_profile"] != RELEASE_EXECUTION_PROFILE or
            values["detector_contract"] != RELEASE_DETECTOR_CONTRACT or
            values["memory_safety_contract"] != RELEASE_MEMORY_SAFETY_CONTRACT):
        raise M6Error(f"{label} has an invalid schema or Release contract")
    if (values["process_exit_observed"] != "1" or
            values["process_handle_retained_until_exit"] != "1" or
            values["process_image_verified_at_launch"] != "1" or
            values["asan_dynamic_runtime_loaded"] != "0" or
            values["asan_options_injected"] != "0"):
        raise M6Error(f"{label} has invalid process or ASan-negative attestations")
    if not same_path(
            pathlib.Path(values["process_image"]), game_paths(game_dir)["game_exe"]):
        raise M6Error(f"{label} process image is not the pinned game executable")
    marker_pid = _parse_decimal_field(values, "pid", 1, 0xFFFFFFFF, label)
    if marker_pid != pid:
        raise M6Error(f"{label} PID does not match the launch manifest")
    exit_code = _parse_decimal_field(values, "exit_code", 0, 0xFFFFFFFF, label)
    expected_status = "zero_exit" if exit_code == 0 else "nonzero_exit"
    if values["status"] != expected_status:
        raise M6Error(f"{label} status does not match its exit code")
    _parse_decimal_field(values, "utc_unix_ms", 1, 0x7FFFFFFFFFFFFFFF, label)
    return {
        "fields": values,
        "pid": marker_pid,
        "exit_code": exit_code,
        "clean_exit": exit_code == 0,
    }


def _parse_launch_manifest(path: pathlib.Path, root: pathlib.Path,
                           game_dir: pathlib.Path,
                           execution_profile: str = ASAN_EXECUTION_PROFILE
                           ) -> dict[str, Any] | None:
    if not path.exists():
        return None
    profile = _validate_execution_profile(execution_profile)
    release = profile == RELEASE_EXECUTION_PROFILE
    values = parse_ini(path, "launch manifest")
    status = values.get("status")
    common_keys = {
        "schema_version", "status", "mode", "utc_unix_ms", "host_pid", "client_pid",
    }
    if status == "launched" and release:
        expected_keys = common_keys | {
            "execution_profile", "detector_contract", "memory_safety_contract",
            "asan_runtime_required", "asan_options_injected",
            "host_asan_dynamic_runtime_loaded", "client_asan_dynamic_runtime_loaded",
            "host_process_exit_marker", "client_process_exit_marker",
            "host_process_image", "client_process_image", "process_exit_monitor",
        }
    elif status == "launched":
        expected_keys = common_keys | {
            "asan_runtime_path", "host_asan_runtime_loaded",
            "client_asan_runtime_loaded", "host_asan_exit_marker",
            "client_asan_exit_marker", "host_asan_log_prefix",
            "client_asan_log_prefix", "host_asan_options", "client_asan_options",
            "host_process_image", "client_process_image", "detector_contract",
            "process_exit_monitor",
        }
    elif status == "failed" and release:
        base_release_keys = common_keys | {
            "error", "execution_profile", "detector_contract",
            "memory_safety_contract", "asan_runtime_required",
            "asan_options_injected", "host_asan_dynamic_runtime_loaded",
            "client_asan_dynamic_runtime_loaded",
        }
        bound_release_keys = base_release_keys | {
            "host_process_exit_marker", "client_process_exit_marker",
            "host_process_image", "client_process_image", "process_exit_monitor",
        }
        if set(values) not in (base_release_keys, bound_release_keys):
            raise M6Error("launch manifest has an unexpected field set")
        expected_keys = set(values)
    elif status == "failed":
        expected_keys = common_keys | {"error"}
    else:
        raise M6Error("launch manifest has an invalid status")
    if set(values) != expected_keys:
        raise M6Error("launch manifest has an unexpected field set")
    expected_schema = "3" if release else "2"
    if (values["schema_version"] != expected_schema or
            values["mode"] != _launcher_mode(profile)):
        raise M6Error("launch manifest has an invalid mode")
    _parse_decimal_field(
        values, "utc_unix_ms", 1, 0x7FFFFFFFFFFFFFFF, "launch manifest")

    result: dict[str, Any] = {
        "fields": values,
        "status": status,
        "pid_source": "launcher_manifest",
    }
    if release:
        if (values["execution_profile"] != RELEASE_EXECUTION_PROFILE or
                values["detector_contract"] != RELEASE_DETECTOR_CONTRACT or
                values["memory_safety_contract"] != RELEASE_MEMORY_SAFETY_CONTRACT or
                values["asan_runtime_required"] != "0" or
                values["asan_options_injected"] != "0" or
                values["host_asan_dynamic_runtime_loaded"] != "0" or
                values["client_asan_dynamic_runtime_loaded"] != "0"):
            raise M6Error("launch manifest has an invalid Release/ASan-negative contract")

    if status == "failed":
        host_pid = _parse_decimal_field(
            values, "host_pid", 0, 0xFFFFFFFF, "launch manifest")
        client_pid = _parse_decimal_field(
            values, "client_pid", 0, 0xFFFFFFFF, "launch manifest")
        if ((host_pid == 0) != (client_pid == 0) or
                (host_pid != 0 and host_pid == client_pid)):
            raise M6Error(
                "failed launch manifest PIDs must be both zero or distinct nonzero values")
        if not values["error"].strip():
            raise M6Error("failed launch manifest has no diagnostic error")
        if release:
            bound_fields_present = "host_process_exit_marker" in values
            if (host_pid == 0 and bound_fields_present) or (
                    host_pid != 0 and not bound_fields_present):
                raise M6Error(
                    "failed Release manifest marker/image bindings do not match its PIDs")
            if bound_fields_present:
                expected_paths = artifact_paths(root)
                for role in ("host", "client"):
                    if not same_path(
                            pathlib.Path(values[f"{role}_process_exit_marker"]),
                            expected_paths[f"{role}_process_exit_marker"]):
                        raise M6Error(
                            f"failed Release manifest has an invalid {role} marker path")
                    if not same_path(
                            pathlib.Path(values[f"{role}_process_image"]),
                            game_paths(game_dir)["game_exe"]):
                        raise M6Error(
                            f"failed Release manifest has an invalid {role} process image")
                if values["process_exit_monitor"] != "launcher_retained_process_handles":
                    raise M6Error(
                        "failed Release manifest has an invalid process-exit monitor")
        result.update({"host_pid": host_pid, "client_pid": client_pid})
        result["pid_claim_scope"] = (
            "No game process IDs were established in the diagnostic manifest."
            if host_pid == 0 else
            "Diagnostic launcher-owned child process IDs only; failed window readiness does "
            "not prove detector, UI, or Lobby outcomes.")
        return result

    host_pid = _parse_decimal_field(
        values, "host_pid", 1, 0xFFFFFFFF, "launch manifest")
    client_pid = _parse_decimal_field(
        values, "client_pid", 1, 0xFFFFFFFF, "launch manifest")
    if host_pid == client_pid:
        raise M6Error("launch manifest host and client PIDs must be distinct")
    expected_paths = artifact_paths(root)
    if release:
        for role in ("host", "client"):
            if not same_path(
                    pathlib.Path(values[f"{role}_process_exit_marker"]),
                    expected_paths[f"{role}_process_exit_marker"]):
                raise M6Error(f"launch manifest has an invalid {role} exit-marker path")
            if not same_path(
                    pathlib.Path(values[f"{role}_process_image"]),
                    game_paths(game_dir)["game_exe"]):
                raise M6Error(f"launch manifest has an invalid {role} process image")
        if values["process_exit_monitor"] != "launcher_retained_process_handles":
            raise M6Error("launch manifest has an invalid process-exit monitor")
        result.update({"host_pid": host_pid, "client_pid": client_pid})
        result["process_exit_markers"] = {
            role: _parse_release_exit_marker(
                expected_paths[f"{role}_process_exit_marker"], role,
                host_pid if role == "host" else client_pid, game_dir)
            for role in ("host", "client")
        }
        result["pid_claim_scope"] = (
            "Launcher-reported process IDs only; they do not prove UI, Lobby, or "
            "external resource-sampling outcomes.")
        return result
    if values["detector_contract"] != "asan_dynamic_native_log_v1":
        raise M6Error("launch manifest has an invalid detector contract")
    if not same_path(
            pathlib.Path(values["asan_runtime_path"]),
            game_paths(game_dir)["asan_runtime"]):
        raise M6Error("launch manifest ASan runtime path is not the pinned game path")
    for role in ("host", "client"):
        if values[f"{role}_asan_runtime_loaded"] != "1":
            raise M6Error(f"launch manifest does not attest the {role} ASan runtime load")
        if not same_path(
                pathlib.Path(values[f"{role}_asan_exit_marker"]),
                expected_paths[f"{role}_asan_exit_marker"]):
            raise M6Error(f"launch manifest has an invalid {role} exit-marker path")
        prefix = asan_log_prefix(root, role)
        if not same_path(pathlib.Path(values[f"{role}_asan_log_prefix"]), prefix):
            raise M6Error(f"launch manifest has an invalid {role} ASan log prefix")
        if values[f"{role}_asan_options"] != build_asan_options(prefix):
            raise M6Error(f"launch manifest has invalid {role} ASAN_OPTIONS")
        if not same_path(
                pathlib.Path(values[f"{role}_process_image"]),
                game_paths(game_dir)["game_exe"]):
            raise M6Error(f"launch manifest has an invalid {role} process image")
    if values["process_exit_monitor"] != "launcher_retained_process_handles":
        raise M6Error("launch manifest has an invalid process-exit monitor")
    result.update({"host_pid": host_pid, "client_pid": client_pid})
    result["process_exit_markers"] = {
        role: _parse_exit_marker(
            expected_paths[f"{role}_asan_exit_marker"], role,
            host_pid if role == "host" else client_pid, root, game_dir)
        for role in ("host", "client")
    }
    result["pid_claim_scope"] = (
        "Launcher-reported process IDs only; they do not prove UI or Lobby outcomes.")
    return result


def _allowlisted_artifacts(
        root: pathlib.Path, launch: dict[str, Any] | None = None,
        execution_profile: str = ASAN_EXECUTION_PROFILE
        ) -> tuple[list[dict[str, Any]], list[str]]:
    profile = _validate_execution_profile(execution_profile)
    release = profile == RELEASE_EXECUTION_PROFILE
    paths = artifact_paths(root)
    selected = {
        paths["capture_plan"], paths["launcher"], paths["launcher_ini"],
        paths["host_config"], paths["client_config"], paths["recovery_sdk"],
        paths["recovery_asan_runtime"],
        *(paths[key] for key in _fresh_output_keys(profile)),
    }
    for role in ("host", "client"):
        run = artifact_dirs(root)[f"{role}_run"]
        for candidate in run.iterdir():
            if candidate.is_symlink() or not candidate.is_file():
                raise M6Error(f"{role} run directory may contain only regular evidence files")
            if not (candidate.name in {"runtime.json", "trace.jsonl"} or
                    ROTATED_TRACE_RE.fullmatch(candidate.name)):
                raise M6Error(f"unexpected {role} run evidence filename: {candidate.name}")
            selected.add(candidate)

        detector = artifact_dirs(root)[f"{role}_detector"]
        native_logs: list[pathlib.Path] = []
        expected_pid = None
        if launch is not None and launch.get("status") == "launched":
            expected_pid = int(launch[f"{role}_pid"])
        for candidate in detector.iterdir():
            if candidate.is_symlink() or not candidate.is_file():
                raise M6Error(
                    f"{role} detector directory may contain only regular evidence files")
            if candidate.name == "process-exit.ini":
                if expected_pid is None:
                    raise M6Error(
                        f"unexpected {role} process-exit marker without a launched process")
                selected.add(candidate)
                continue
            if release:
                raise M6Error(
                    f"unexpected {role} Release process-evidence filename: {candidate.name}")
            match = ASAN_LOG_RE.fullmatch(candidate.name)
            if match is None:
                raise M6Error(f"unexpected {role} detector filename: {candidate.name}")
            log_pid = int(match.group(1))
            if log_pid > 0xFFFFFFFF:
                raise M6Error(f"{role} ASan log PID is outside the Windows DWORD range")
            if candidate.stat().st_size > ASAN_LOG_MAX_BYTES:
                raise M6Error(
                    f"{role} ASan log exceeds {ASAN_LOG_MAX_BYTES} bytes: {candidate.name}")
            if expected_pid is not None and log_pid != expected_pid:
                raise M6Error(f"{role} ASan log PID does not match the launch manifest")
            native_logs.append(candidate)
            selected.add(candidate)
        if len(native_logs) > 1:
            raise M6Error(f"{role} detector directory contains multiple ASan logs")
        if expected_pid is not None and not release:
            selected.add(detector / f"asan.{expected_pid}")
    ui = artifact_dirs(root)["ui"]
    ui_paths: set[pathlib.Path] = set()
    for candidate in ui.iterdir():
        if candidate.is_symlink() or not candidate.is_file():
            raise M6Error("UI evidence directory may contain only regular screenshot files")
        if not UI_SCREENSHOT_RE.fullmatch(candidate.name):
            raise M6Error(f"unexpected UI evidence filename: {candidate.name}")
        ui_paths.add(candidate)
        if len(ui_paths) > UI_SCREENSHOT_MAX_COUNT:
            raise M6Error(
                f"UI evidence exceeds {UI_SCREENSHOT_MAX_COUNT} screenshots")
        selected.add(candidate)
    artifacts: list[dict[str, Any]] = []
    ui_total_bytes = 0
    for path in sorted(selected, key=lambda item: item.as_posix().casefold()):
        require_no_symlink_chain(path, root, "allowlisted artifact")
        if path in ui_paths:
            if path.is_symlink() or not path.is_file():
                raise M6Error(f"UI screenshot changed during validation: {path.name}")
            screenshot = _validated_ui_screenshot(path)
            ui_total_bytes += int(screenshot["byte_count"])
            if ui_total_bytes > UI_SCREENSHOT_MAX_TOTAL_BYTES:
                raise M6Error(
                    "UI evidence exceeds "
                    f"{UI_SCREENSHOT_MAX_TOTAL_BYTES} aggregate bytes")
            artifacts.append({
                "relative_path": path.relative_to(root).as_posix(),
                **screenshot,
            })
            continue
        if path.exists():
            if path.is_symlink() or not path.is_file():
                raise M6Error(f"allowlisted artifact is not a regular file: {path}")
            artifacts.append({
                "relative_path": path.relative_to(root).as_posix(),
                "byte_count": path.stat().st_size,
                "sha256": sha256_file(path),
            })
    expected_outputs = [
        RELATIVE_FILES[key].as_posix() for key in _fresh_output_keys(profile)
    ] + [
        "host/run/runtime.json", "host/run/trace.jsonl",
        "client/run/runtime.json", "client/run/trace.jsonl",
    ]
    if (launch is not None and launch.get("status") == "launched" and
            not release):
        expected_outputs.extend([
            f"host/detector/asan.{launch['host_pid']}",
            f"client/detector/asan.{launch['client_pid']}",
        ])
    present = {item["relative_path"] for item in artifacts}
    missing = sorted(path for path in expected_outputs if path not in present)
    return artifacts, missing


def _unproven_dod() -> dict[str, Any]:
    criteria = [
        "ui_lobby_browser_visibility",
        "exact_target_lobby_match",
        "host_client_join_success",
        "identical_two_member_rosters",
        "required_notifications",
        "client_leave",
        "host_destroy_and_withdrawal",
        "ten_consecutive_cycles",
        "crash_deadlock_and_resource_bounds",
    ]
    return {
        "overall_status": "unproven",
        "criteria": [
            {
                "criterion": criterion,
                "status": "unproven",
                "reason": (
                    "The controller hashes files but does not inspect UI state or validate "
                    "game-level trace semantics."),
            }
            for criterion in criteria
        ],
        "inference_boundary": (
            "File or trace presence, launcher status, and reported PIDs never imply a DoD pass."),
    }


def _asan_detector_contract(root: pathlib.Path, game_dir: pathlib.Path,
                            state: dict[str, Any]) -> dict[str, Any]:
    paths = artifact_paths(root)
    baseline = validated_preexisting_asan_runtime(state)
    return {
        "claim_scope": (
            "Detector provenance and files only; ASan initialization, findings, clean "
            "termination, and UAF status require semantic validation."),
        "instrumented_emulator_sha256": expected_hashes()["emulator"],
        "runtime": {
            "basename": ASAN_RUNTIME,
            "deployed_path": str(game_paths(game_dir)["asan_runtime"]),
            "sha256": expected_hashes()["asan_runtime"],
            "preexisting_baseline": baseline,
            "baseline_recovery_path": (
                str(paths["recovery_asan_runtime"]) if baseline["present"] else None),
        },
        "launcher_attestation": {
            "detector_contract": "asan_dynamic_native_log_v1",
            "launch_manifest_schema_version": 2,
            "process_exit_marker_schema_version": 2,
            "runtime_path_and_both_process_module_loads_before_manifest": True,
            "required_loaded_flag": "1",
            "process_exit_monitor": "launcher_retained_process_handles",
            "process_exit_observed_flag": "1",
            "process_handle_retained_until_exit_flag": "1",
            "required_native_log_initialization_marker_count": 1,
            "required_native_log_finding_marker_count": 0,
        },
        "roles": {
            role: {
                "log_prefix": str(asan_log_prefix(root, role)),
                "options": build_asan_options(asan_log_prefix(root, role)),
                "native_log_name": "asan.<launcher_pid>",
                "native_log_max_bytes": ASAN_LOG_MAX_BYTES,
                "exit_marker": str(paths[f"{role}_asan_exit_marker"]),
            }
            for role in ("host", "client")
        },
    }


def _release_memory_safety_contract(root: pathlib.Path,
                                    game_dir: pathlib.Path,
                                    state: dict[str, Any]) -> dict[str, Any]:
    paths = artifact_paths(root)
    return {
        "execution_profile": RELEASE_EXECUTION_PROFILE,
        "detector_contract": RELEASE_DETECTOR_CONTRACT,
        "memory_safety_contract": RELEASE_MEMORY_SAFETY_CONTRACT,
        "live_game_emulator_instrumented": False,
        "asan_runtime_deployed": False,
        "asan_options_injected": False,
        "preexisting_asan_runtime_unchanged": validated_preexisting_asan_runtime(state),
        "release_emulator": {
            "deployed_path": str(game_paths(game_dir)["renamed_emulator"]),
            "sha256": expected_hashes(RELEASE_EXECUTION_PROFILE)["emulator"],
        },
        "launcher_attestation": {
            "launch_manifest_schema_version": 3,
            "process_exit_marker_schema_version": 3,
            "process_exit_monitor": "launcher_retained_process_handles",
            "required_process_exit_observed_flag": "1",
            "required_process_handle_retained_until_exit_flag": "1",
            "required_process_image_verified_at_launch_flag": "1",
            "required_asan_dynamic_runtime_loaded_flag": "0",
            "required_asan_options_injected_flag": "0",
        },
        "roles": {
            role: {
                "exit_marker": str(paths[f"{role}_process_exit_marker"]),
                "process_image": str(game_paths(game_dir)["game_exe"]),
            }
            for role in ("host", "client")
        },
        "external_sampling_boundary": (
            "Working-set/private-bytes/handle sampling and its semantic bounds are "
            "validated outside this controller artifact root; this controller makes no "
            "resource-bound pass claim."),
    }


def command_finalize(args: argparse.Namespace) -> dict[str, Any]:
    require_windows()
    require_game_stopped()
    root, game_dir, state = _validate_state(
        pathlib.Path(args.artifact_root), pathlib.Path(args.game_dir))
    execution_profile = _state_execution_profile(state)
    observation = _observe_game(
        game_dir, root, validated_preexisting_asan_runtime(state), execution_profile)
    if observation["condition"] != "restored":
        raise M6Error("finalize requires the exact genuine SDK to be restored first")
    final_path = artifact_paths(root)["final_manifest"]
    if state["status"] == "finalized":
        audit_args = argparse.Namespace(
            artifact_root=str(root), game_dir=str(game_dir))
        report = command_audit(audit_args)
        if not report["ok"]:
            raise M6Error("existing final manifest failed audit")
        return {"ok": True, "status": "finalized", "already_finalized": True,
                "final_manifest": str(final_path), "audit": report}
    if state["status"] != "restored":
        raise M6Error(f"cannot finalize from controller status {state['status']!r}")
    if final_path.exists():
        raise M6Error("final manifest exists without finalized controller state")

    launch = _parse_launch_manifest(
        artifact_paths(root)["launch_manifest"], root, game_dir, execution_profile)
    artifacts, missing = _allowlisted_artifacts(root, launch, execution_profile)
    manifest = {
        "schema_version": SCHEMA_VERSION,
        "artifact_kind": "ror2_m6_final_manifest",
        "generated_utc": utc_now(),
        "artifact_root": str(root),
        "game_dir": str(game_dir),
        "controller_sha256": sha256_file(pathlib.Path(__file__)),
        "pre_finalize_controller_state_sha256": sha256_file(root / STATE_NAME),
        "capture_plan_sha256": state["bindings"]["capture_plan"],
        "execution_profile": execution_profile,
        "expected_sha256": expected_hashes(execution_profile),
        "game_install": observation,
        "launch_provenance": launch,
        "artifacts": artifacts,
        "missing_expected_artifacts": missing,
        "excluded_sensitive_scope": [
            "host/profile/**", "client/profile/**",
        ],
        "definition_of_done": _unproven_dod(),
    }
    if execution_profile == RELEASE_EXECUTION_PROFILE:
        manifest["detector_contract"] = RELEASE_DETECTOR_CONTRACT
        manifest["memory_safety_contract"] = _release_memory_safety_contract(
            root, game_dir, state)
    else:
        manifest["asan_detector_contract"] = _asan_detector_contract(
            root, game_dir, state)
    atomic_write_json(final_path, manifest)
    final_hash = sha256_file(final_path)
    state["final_manifest_sha256"] = final_hash
    write_state(root, state, "finalized")
    return {
        "ok": True, "status": "finalized", "already_finalized": False,
        "final_manifest": str(final_path), "final_manifest_sha256": final_hash,
        "missing_expected_artifacts": missing,
        "definition_of_done": "unproven",
    }


def command_audit(args: argparse.Namespace) -> dict[str, Any]:
    require_windows()
    root, game_dir, state = _validate_state(
        pathlib.Path(args.artifact_root), pathlib.Path(args.game_dir))
    execution_profile = _state_execution_profile(state)
    errors: list[str] = []
    final_path = artifact_paths(root)["final_manifest"]
    if state["status"] != "finalized":
        errors.append("controller state is not finalized")
    stored_hash = state.get("final_manifest_sha256")
    actual_hash = hash_if_file(final_path)
    if not isinstance(stored_hash, str) or stored_hash != actual_hash:
        errors.append("final manifest hash does not match controller state")
    try:
        manifest = read_json(final_path, "final manifest")
    except M6Error as error:
        return {"ok": False, "status": "audit_failed", "errors": errors + [str(error)]}
    if (manifest.get("schema_version") != SCHEMA_VERSION or
            manifest.get("artifact_kind") != "ror2_m6_final_manifest"):
        errors.append("final manifest schema or kind is invalid")
    if manifest.get("execution_profile") != execution_profile:
        errors.append("final manifest execution profile does not match controller state")
    if manifest.get("expected_sha256") != expected_hashes(execution_profile):
        errors.append("final manifest hash pins do not match this controller")
    if manifest.get("controller_sha256") != sha256_file(pathlib.Path(__file__)):
        errors.append("final manifest was produced by a different controller revision")
    if execution_profile == RELEASE_EXECUTION_PROFILE:
        if "asan_detector_contract" in manifest:
            errors.append("Release final manifest must not contain an ASan detector contract")
        if manifest.get("detector_contract") != RELEASE_DETECTOR_CONTRACT:
            errors.append("Release final manifest detector contract is not none")
        if manifest.get("memory_safety_contract") != _release_memory_safety_contract(
                root, game_dir, state):
            errors.append(
                "final manifest external resource-sampling contract does not match state")
    elif manifest.get("asan_detector_contract") != _asan_detector_contract(
            root, game_dir, state):
        errors.append("final manifest ASan detector contract does not match controller state")
    dod = manifest.get("definition_of_done")
    if not isinstance(dod, dict) or dod.get("overall_status") != "unproven":
        errors.append("final manifest must keep overall DoD explicitly unproven")
    else:
        criteria = dod.get("criteria")
        if not isinstance(criteria, list) or not criteria or any(
                not isinstance(item, dict) or item.get("status") != "unproven"
                for item in criteria):
            errors.append("every finalized DoD criterion must remain explicitly unproven")

    current_launch: dict[str, Any] | None = None
    try:
        current_launch = _parse_launch_manifest(
            artifact_paths(root)["launch_manifest"], root, game_dir,
            execution_profile)
    except M6Error as error:
        errors.append(str(error))
    else:
        if manifest.get("launch_provenance") != current_launch:
            errors.append("launch provenance changed after finalize")
    try:
        current_artifacts, current_missing = _allowlisted_artifacts(
            root, current_launch, execution_profile)
    except M6Error as error:
        errors.append(str(error))
    else:
        if manifest.get("artifacts") != current_artifacts:
            errors.append("one or more allowlisted artifacts changed after finalize")
        if manifest.get("missing_expected_artifacts") != current_missing:
            errors.append("expected artifact presence changed after finalize")
    observation = _observe_game(
        game_dir, root, validated_preexisting_asan_runtime(state), execution_profile)
    if observation["condition"] != "restored":
        errors.append("game directory is no longer in the exact restored state")
    blocked = running_blocked_processes()
    if blocked:
        errors.append("RoR2 processes are running during the audit snapshot")
    return {
        "ok": not errors,
        "status": "audited" if not errors else "audit_failed",
        "errors": errors,
        "final_manifest": str(final_path),
        "final_manifest_sha256": actual_hash,
        "game_install": observation,
        "blocked_processes": blocked,
        "definition_of_done": "unproven",
    }


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    subparsers = parser.add_subparsers(dest="command", required=True)

    prepare = subparsers.add_parser(
        "prepare", help="prepare an isolated persistent capture root; do not deploy")
    prepare.add_argument("--artifact-root", required=True)
    prepare.add_argument("--game-dir", required=True)
    prepare.add_argument("--launcher", required=True)
    prepare.add_argument("--proxy", required=True)
    prepare.add_argument("--emulator", required=True)
    prepare.add_argument(
        "--execution-profile", choices=sorted(EXECUTION_PROFILES),
        default=ASAN_EXECUTION_PROFILE,
        help=("launch/deployment profile; Release is explicit and uses external process "
              "resource sampling instead of ASan"))
    prepare.add_argument(
        "--asan-runtime",
        help="required only for the default asan_instrumented_v1 profile")
    prepare.add_argument("--run-label", required=True)
    prepare.add_argument("--host-instance", default="host")
    prepare.add_argument("--client-instance", default="client")
    prepare.add_argument("--host-display", default="Host")
    prepare.add_argument("--client-display", default="Client")
    prepare.add_argument("--discovery-first", type=int, default=55789)
    prepare.add_argument("--discovery-last", type=int, default=55798)
    prepare.add_argument("--client-delay-ms", type=int, default=20000)
    prepare.add_argument("--game-args", default=DEFAULT_GAME_ARGS)
    prepare.set_defaults(handler=command_prepare)

    deploy = subparsers.add_parser("deploy", help="atomically deploy pinned proxy and emulator")
    deploy.add_argument("--artifact-root", required=True)
    deploy.add_argument("--game-dir", required=True)
    deploy.set_defaults(handler=command_deploy)

    restore = subparsers.add_parser("restore", help="atomically restore and verify the genuine SDK")
    restore.add_argument("--artifact-root", required=True)
    restore.add_argument("--game-dir", required=True)
    restore.set_defaults(handler=command_restore)

    status = subparsers.add_parser("status", help="read-only validation and state report")
    status.add_argument("--artifact-root", required=True)
    status.add_argument("--game-dir")
    status.add_argument(
        "--expect", choices=("any", "prepared", "deployed", "restored", "finalized"),
        default="any")
    status.set_defaults(handler=command_status)

    finalize = subparsers.add_parser(
        "finalize", help="hash allowlisted artifacts after restore; keep all DoD claims unproven")
    finalize.add_argument("--artifact-root", required=True)
    finalize.add_argument("--game-dir", required=True)
    finalize.set_defaults(handler=command_finalize)

    audit = subparsers.add_parser("audit", help="read-only verification of a final manifest")
    audit.add_argument("--artifact-root", required=True)
    audit.add_argument("--game-dir", required=True)
    audit.set_defaults(handler=command_audit)
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        result = args.handler(args)
    except (M6Error, OSError, ValueError) as error:
        print(json.dumps({"ok": False, "error": str(error)}, sort_keys=True), file=sys.stderr)
        return 2
    print(json.dumps(result, indent=2, sort_keys=True))
    return 0 if result.get("ok") else 1


if __name__ == "__main__":
    raise SystemExit(main())
