#!/usr/bin/env python3
"""Atomic, read-only Windows resource sampler for a RoR2 M6 process pair.

This companion does not control either game.  ``sample`` opens the two named
PIDs only for query/read access and records PROCESS_MEMORY_COUNTERS_EX plus the
handle count.  ``wait-exit`` may keep query/synchronize handles open to observe
exit codes.  It never claims use-after-free coverage; that requires separate
full-process instrumentation and remains unproven in the generated document.
"""

from __future__ import annotations

import argparse
import ctypes
import datetime as dt
import json
import math
import ntpath
import os
import pathlib
import sys
import tempfile
import time
from ctypes import wintypes
from typing import Any, Callable, Optional


ARTIFACT_KIND = "ror2_m6_resource_evidence"
SCHEMA_VERSION = 1
STILL_ACTIVE = 259
MAX_WAIT_SECONDS = 3600.0
MAX_JSON_DOCUMENT_BYTES = 8 * 1024 * 1024
MAX_JSON_NESTING = 128
MAX_WINDOWS_PID = 0xFFFFFFFF
PROCESS_QUERY_INFORMATION = 0x0400
PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
PROCESS_VM_READ = 0x0010
SYNCHRONIZE = 0x00100000
MAX_IMAGE_PATH_CHARS = 32767


class SampleError(RuntimeError):
    pass


def _strict_json_loads(content: bytes) -> Any:
    def reject_constant(value: str) -> None:
        raise ValueError(f"non-finite JSON number {value!r} is not permitted")

    def unique_object(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
        result: dict[str, Any] = {}
        for key, value in pairs:
            if key in result:
                raise ValueError(f"duplicate JSON object key {key!r}")
            result[key] = value
        return result

    return json.loads(
        content, parse_constant=reject_constant, object_pairs_hook=unique_object)


class PROCESS_MEMORY_COUNTERS_EX(ctypes.Structure):
    _fields_ = [
        ("cb", wintypes.DWORD),
        ("PageFaultCount", wintypes.DWORD),
        ("PeakWorkingSetSize", ctypes.c_size_t),
        ("WorkingSetSize", ctypes.c_size_t),
        ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
        ("QuotaPagedPoolUsage", ctypes.c_size_t),
        ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
        ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
        ("PagefileUsage", ctypes.c_size_t),
        ("PeakPagefileUsage", ctypes.c_size_t),
        ("PrivateUsage", ctypes.c_size_t),
    ]


class FILETIME(ctypes.Structure):
    _fields_ = [
        ("dwLowDateTime", wintypes.DWORD),
        ("dwHighDateTime", wintypes.DWORD),
    ]


def _require_windows() -> None:
    if os.name != "nt":
        raise SampleError("process sampling is available only on Windows")


def _utc_now() -> str:
    return dt.datetime.now(dt.timezone.utc).isoformat().replace("+00:00", "Z")


def _atomic_write(path: pathlib.Path, value: dict[str, Any]) -> None:
    path = path.resolve()
    path.parent.mkdir(parents=True, exist_ok=True)
    descriptor, name = tempfile.mkstemp(
        prefix=path.name + ".", suffix=".tmp", dir=str(path.parent))
    temporary = pathlib.Path(name)
    try:
        with os.fdopen(descriptor, "w", encoding="utf-8", newline="\n") as stream:
            json.dump(value, stream, indent=2, sort_keys=True)
            stream.write("\n")
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temporary, path)
    finally:
        if temporary.exists():
            temporary.unlink()


def _read_document(path: pathlib.Path) -> dict[str, Any]:
    try:
        before = path.stat()
        if before.st_size > MAX_JSON_DOCUMENT_BYTES:
            raise SampleError(
                f"resource evidence exceeds the {MAX_JSON_DOCUMENT_BYTES}-byte JSON limit")
        with path.open("rb") as stream:
            content = stream.read(MAX_JSON_DOCUMENT_BYTES + 1)
        if len(content) > MAX_JSON_DOCUMENT_BYTES:
            raise SampleError(
                f"resource evidence exceeds the {MAX_JSON_DOCUMENT_BYTES}-byte JSON limit")
        after = path.stat()
        if (before.st_size != after.st_size or before.st_mtime_ns != after.st_mtime_ns or
                len(content) != before.st_size):
            raise SampleError("resource evidence changed while it was being read")
        depth = 0
        in_string = False
        escaped = False
        for byte in content:
            if in_string:
                if escaped:
                    escaped = False
                elif byte == 0x5C:
                    escaped = True
                elif byte == 0x22:
                    in_string = False
                continue
            if byte == 0x22:
                in_string = True
            elif byte in (0x5B, 0x7B):
                depth += 1
                if depth > MAX_JSON_NESTING:
                    raise SampleError(
                        f"resource evidence exceeds {MAX_JSON_NESTING} JSON nesting levels")
            elif byte in (0x5D, 0x7D):
                depth -= 1
        value = _strict_json_loads(content)
    except SampleError:
        raise
    except (OSError, UnicodeError, ValueError, RecursionError) as error:
        raise SampleError(f"could not read resource evidence {path}: {error}") from error
    if not isinstance(value, dict):
        raise SampleError("resource evidence must be a JSON object")
    if (value.get("artifact_kind") != ARTIFACT_KIND or
            value.get("schema_version") != SCHEMA_VERSION):
        raise SampleError("resource evidence has the wrong artifact kind/schema")
    return value


def _validate_pid(pid: Any, label: str) -> int:
    if (not isinstance(pid, int) or isinstance(pid, bool) or
            not 0 < pid <= MAX_WINDOWS_PID):
        raise SampleError(
            f"{label} PID must be an integer in the Windows DWORD range 1..{MAX_WINDOWS_PID}")
    return pid


def _validate_role_pids(pids: Any) -> dict[str, int]:
    if not isinstance(pids, dict) or set(pids) != {"host", "client"}:
        raise SampleError("exactly the host and client PIDs are required")
    validated = {
        role: _validate_pid(pids.get(role), role)
        for role in ("host", "client")
    }
    if validated["host"] == validated["client"]:
        raise SampleError("host and client PIDs must differ")
    return validated


def _normalize_image_path(value: Any, label: str) -> str:
    if (not isinstance(value, str) or not value or
            len(value) > MAX_IMAGE_PATH_CHARS or not ntpath.isabs(value)):
        raise SampleError(f"{label} image path must be a non-empty absolute Windows path")
    return ntpath.normcase(ntpath.normpath(value))


def _validate_process_identity(identity: Any, label: str) -> dict[str, Any]:
    expected = {"creation_time_100ns", "image_path"}
    if not isinstance(identity, dict) or set(identity) != expected:
        raise SampleError(
            f"{label} process identity must contain exactly {sorted(expected)!r}")
    creation = identity.get("creation_time_100ns")
    if not isinstance(creation, int) or isinstance(creation, bool) or creation <= 0:
        raise SampleError(f"{label} process creation time must be a positive integer")
    return {
        "creation_time_100ns": creation,
        "image_path": _normalize_image_path(identity.get("image_path"), label),
    }


def _validate_role_identities(identities: Any) -> dict[str, dict[str, Any]]:
    if not isinstance(identities, dict) or set(identities) != {"host", "client"}:
        raise SampleError("exactly the host and client process identities are required")
    return {
        role: _validate_process_identity(identities.get(role), role)
        for role in ("host", "client")
    }


def _validate_metrics(metrics: Any, role: str) -> dict[str, int]:
    expected = {"private_bytes", "working_set_bytes", "handle_count"}
    if not isinstance(metrics, dict) or set(metrics) != expected:
        raise SampleError(
            f"{role} metrics must contain exactly {sorted(expected)!r}")
    if any(not isinstance(metrics[key], int) or isinstance(metrics[key], bool) or
           metrics[key] < 0 for key in expected):
        raise SampleError(f"{role} metrics must be non-negative integers")
    return {key: metrics[key] for key in expected}


def _validate_existing_samples(samples: Any, role: str) -> set[int]:
    if not isinstance(samples, list):
        raise SampleError(f"resource evidence {role} samples must be an array")
    cycles: set[int] = set()
    for index, sample in enumerate(samples):
        if not isinstance(sample, dict):
            raise SampleError(f"{role} sample {index} must be an object")
        cycle = sample.get("cycle")
        if (not isinstance(cycle, int) or isinstance(cycle, bool) or
                not 0 <= cycle <= 10 or cycle in cycles):
            raise SampleError(f"{role} sample {index} has an invalid or duplicate cycle")
        expected_phase = "baseline" if cycle == 0 else f"after-cycle-{cycle}"
        if sample.get("phase") != expected_phase:
            raise SampleError(f"{role} sample {index} has an invalid phase")
        if not isinstance(sample.get("time_utc"), str) or not sample.get("time_utc"):
            raise SampleError(f"{role} sample {index} has an invalid UTC timestamp")
        _validate_metrics({
            key: sample.get(key)
            for key in ("private_bytes", "working_set_bytes", "handle_count")
        }, f"{role} sample {index}")
        cycles.add(cycle)
    return cycles


def initialize_document(run_id: str, host_pid: int, client_pid: int,
                        private_growth: int, working_set_growth: int,
                        handle_growth: int,
                        process_identities: dict[str, dict[str, Any]]) -> dict[str, Any]:
    if not isinstance(run_id, str) or not run_id or len(run_id) > 64:
        raise SampleError("run_id must contain 1-64 characters")
    host_pid = _validate_pid(host_pid, "host")
    client_pid = _validate_pid(client_pid, "client")
    if host_pid == client_pid:
        raise SampleError("host and client PIDs must differ")
    bounds = {
        "max_private_bytes_growth": private_growth,
        "max_working_set_bytes_growth": working_set_growth,
        "max_handle_count_growth": handle_growth,
    }
    if any(not isinstance(value, int) or isinstance(value, bool) or value < 0
           for value in bounds.values()):
        raise SampleError("all resource growth bounds must be non-negative integers")
    identities = _validate_role_identities(process_identities)
    return {
        "artifact_kind": ARTIFACT_KIND,
        "schema_version": SCHEMA_VERSION,
        "run_id": run_id,
        "created_utc": _utc_now(),
        "bounds": bounds,
        "roles": {
            "host": {"pid": host_pid, "process_identity": identities["host"],
                     "samples": [], "termination": {
                "observed": False, "exit_code": None, "forced": None}},
            "client": {"pid": client_pid, "process_identity": identities["client"],
                       "samples": [], "termination": {
                "observed": False, "exit_code": None, "forced": None}},
        },
        "deadlock_watchdog": {
            "status": "unproven", "scope": "ten_cycle_sequence",
            "timeout_seconds": None,
        },
        "use_after_free_detector": {
            "status": "unproven",
            "detector": None,
            "scope": "both_ror2_processes_full_capture",
            "evidence_file": None,
            "evidence_sha256": None,
            "detector_exit_code": None,
            "reason": "read-only process metrics cannot detect use-after-free",
        },
    }


def _kernel_api() -> tuple[Any, Any]:
    _require_windows()
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    psapi = ctypes.WinDLL("psapi", use_last_error=True)
    kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    kernel32.OpenProcess.restype = wintypes.HANDLE
    kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
    kernel32.CloseHandle.restype = wintypes.BOOL
    kernel32.GetProcessHandleCount.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
    kernel32.GetProcessHandleCount.restype = wintypes.BOOL
    kernel32.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
    kernel32.GetExitCodeProcess.restype = wintypes.BOOL
    kernel32.GetProcessTimes.argtypes = [
        wintypes.HANDLE, ctypes.POINTER(FILETIME), ctypes.POINTER(FILETIME),
        ctypes.POINTER(FILETIME), ctypes.POINTER(FILETIME)]
    kernel32.GetProcessTimes.restype = wintypes.BOOL
    kernel32.QueryFullProcessImageNameW.argtypes = [
        wintypes.HANDLE, wintypes.DWORD, wintypes.LPWSTR,
        ctypes.POINTER(wintypes.DWORD)]
    kernel32.QueryFullProcessImageNameW.restype = wintypes.BOOL
    psapi.GetProcessMemoryInfo.argtypes = [
        wintypes.HANDLE, ctypes.POINTER(PROCESS_MEMORY_COUNTERS_EX), wintypes.DWORD]
    psapi.GetProcessMemoryInfo.restype = wintypes.BOOL
    return kernel32, psapi


def _open_process(pid: int, access: int) -> tuple[Any, Any]:
    kernel32, _ = _kernel_api()
    handle = kernel32.OpenProcess(access, False, pid)
    if not handle:
        raise SampleError(
            f"OpenProcess({pid}) failed with Windows error {ctypes.get_last_error()}")
    return kernel32, handle


def _read_creation_time_from_handle(kernel32: Any, handle: Any, pid: int) -> int:
    created = FILETIME()
    exited = FILETIME()
    kernel = FILETIME()
    user = FILETIME()
    if not kernel32.GetProcessTimes(
            handle, ctypes.byref(created), ctypes.byref(exited),
            ctypes.byref(kernel), ctypes.byref(user)):
        raise SampleError(
            f"GetProcessTimes({pid}) failed with Windows error {ctypes.get_last_error()}")
    return (int(created.dwHighDateTime) << 32) | int(created.dwLowDateTime)


def _read_identity_from_handle(kernel32: Any, handle: Any, pid: int) -> dict[str, Any]:
    creation = _read_creation_time_from_handle(kernel32, handle, pid)
    image_buffer = ctypes.create_unicode_buffer(MAX_IMAGE_PATH_CHARS + 1)
    image_length = wintypes.DWORD(len(image_buffer))
    if not kernel32.QueryFullProcessImageNameW(
            handle, 0, image_buffer, ctypes.byref(image_length)):
        raise SampleError(
            f"QueryFullProcessImageNameW({pid}) failed with Windows error "
            f"{ctypes.get_last_error()}")
    return _validate_process_identity({
        "creation_time_100ns": creation,
        "image_path": image_buffer.value,
    }, f"process {pid}")


def _read_exit_code_from_handle(kernel32: Any, handle: Any, pid: int) -> int:
    code = wintypes.DWORD()
    if not kernel32.GetExitCodeProcess(handle, ctypes.byref(code)):
        raise SampleError(
            f"GetExitCodeProcess({pid}) failed with Windows error "
            f"{ctypes.get_last_error()}")
    return int(code.value)


def read_process_identity(pid: int) -> dict[str, Any]:
    """Return the immutable Windows identity used to detect numeric-PID reuse."""
    pid = _validate_pid(pid, "process")
    kernel32, handle = _open_process(pid, PROCESS_QUERY_LIMITED_INFORMATION)
    try:
        return _read_identity_from_handle(kernel32, handle, pid)
    finally:
        kernel32.CloseHandle(handle)


def _read_metrics_from_handle(kernel32: Any, psapi: Any, handle: Any,
                              pid: int) -> dict[str, int]:
    counters = PROCESS_MEMORY_COUNTERS_EX()
    counters.cb = ctypes.sizeof(counters)
    if not psapi.GetProcessMemoryInfo(
            handle, ctypes.byref(counters), ctypes.sizeof(counters)):
        raise SampleError(
            f"GetProcessMemoryInfo({pid}) failed with Windows error "
            f"{ctypes.get_last_error()}")
    handles = wintypes.DWORD()
    if not kernel32.GetProcessHandleCount(handle, ctypes.byref(handles)):
        raise SampleError(
            f"GetProcessHandleCount({pid}) failed with Windows error "
            f"{ctypes.get_last_error()}")
    return {
        "private_bytes": int(counters.PrivateUsage),
        "working_set_bytes": int(counters.WorkingSetSize),
        "handle_count": int(handles.value),
    }


def read_process_snapshot(pid: int) -> dict[str, Any]:
    """Read identity and metrics from one retained process handle."""
    pid = _validate_pid(pid, "process")
    kernel32, psapi = _kernel_api()
    handle = kernel32.OpenProcess(
        PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, False, pid)
    if not handle:
        raise SampleError(
            f"OpenProcess({pid}) failed with Windows error {ctypes.get_last_error()}")
    try:
        return {
            "process_identity": _read_identity_from_handle(kernel32, handle, pid),
            "metrics": _read_metrics_from_handle(kernel32, psapi, handle, pid),
        }
    finally:
        kernel32.CloseHandle(handle)


def read_metrics(pid: int) -> dict[str, int]:
    """Read metrics without changing process state."""
    return read_process_snapshot(pid)["metrics"]


def append_sample(document: dict[str, Any], cycle: int, phase: str,
                  snapshot_reader: Callable[[int], dict[str, Any]] =
                  read_process_snapshot) -> dict[str, Any]:
    if not isinstance(cycle, int) or isinstance(cycle, bool) or not 0 <= cycle <= 10:
        raise SampleError("cycle must be an integer from 0 through 10")
    if not isinstance(phase, str) or not phase or len(phase) > 64:
        raise SampleError("phase must contain 1-64 characters")
    expected_phase = "baseline" if cycle == 0 else f"after-cycle-{cycle}"
    if phase != expected_phase:
        raise SampleError(
            f"cycle {cycle} phase must be {expected_phase!r}, not {phase!r}")
    roles = document.get("roles")
    if not isinstance(roles, dict):
        raise SampleError("resource evidence roles object is missing")
    role_state: dict[str, tuple[int, dict[str, Any]]] = {}
    for role in ("host", "client"):
        role_doc = roles.get(role)
        if not isinstance(role_doc, dict):
            raise SampleError(f"resource evidence {role} role is missing")
        pid = _validate_pid(role_doc.get("pid"), role)
        identity = _validate_process_identity(
            role_doc.get("process_identity"), role)
        samples = role_doc.get("samples")
        observed_cycles = _validate_existing_samples(samples, role)
        if cycle in observed_cycles:
            raise SampleError(f"cycle {cycle} already has a {role} sample")
        role_state[role] = (pid, identity)
    staged: dict[str, dict[str, Any]] = {}
    for role in ("host", "client"):
        pid, expected_identity = role_state[role]
        snapshot = snapshot_reader(pid)
        if not isinstance(snapshot, dict) or set(snapshot) != {"process_identity", "metrics"}:
            raise SampleError(f"{role} snapshot has an invalid shape")
        observed_identity = _validate_process_identity(
            snapshot.get("process_identity"), f"observed {role}")
        if observed_identity != expected_identity:
            raise SampleError(
                f"{role} PID {pid} no longer identifies the initialized process")
        staged[role] = _validate_metrics(snapshot.get("metrics"), role)
    observed_utc = _utc_now()
    for role in ("host", "client"):
        sample = {
            "cycle": cycle,
            "phase": phase,
            "time_utc": observed_utc,
            **staged[role],
        }
        document["roles"][role]["samples"].append(sample)
        document["roles"][role]["samples"].sort(key=lambda item: item["cycle"])
    document["updated_utc"] = observed_utc
    return document


def wait_for_exit(pids: dict[str, int], identities: dict[str, dict[str, Any]],
                  timeout_seconds: float) -> dict[str, Optional[int]]:
    pids = _validate_role_pids(pids)
    identities = _validate_role_identities(identities)
    if (isinstance(timeout_seconds, bool) or
            not isinstance(timeout_seconds, (int, float)) or
            not math.isfinite(timeout_seconds) or
            not 0 < timeout_seconds <= MAX_WAIT_SECONDS):
        raise SampleError(
            f"timeout_seconds must be finite and between 0 and {MAX_WAIT_SECONDS:g}")
    _require_windows()
    kernel32, _ = _kernel_api()
    handles: dict[str, Any] = {}
    exit_codes: dict[str, Optional[int]] = {}
    try:
        for role, pid in pids.items():
            handle = kernel32.OpenProcess(
                PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, False, pid)
            if not handle:
                raise SampleError(
                    f"OpenProcess({pid}) failed with Windows error {ctypes.get_last_error()}")
            handles[role] = handle
            expected_identity = identities[role]
            observed_creation = _read_creation_time_from_handle(
                kernel32, handle, pid)
            if observed_creation != expected_identity["creation_time_100ns"]:
                raise SampleError(
                    f"{role} PID {pid} no longer identifies the initialized process")
            code = _read_exit_code_from_handle(kernel32, handle, pid)
            if code == STILL_ACTIVE:
                try:
                    observed_identity = _read_identity_from_handle(
                        kernel32, handle, pid)
                except SampleError:
                    # QueryFullProcessImageNameW is not valid after process
                    # termination.  If the process exited during this identity
                    # read, its already-matched creation time still binds this
                    # retained handle without trusting the numeric PID alone.
                    code = _read_exit_code_from_handle(kernel32, handle, pid)
                    if code == STILL_ACTIVE:
                        raise
                else:
                    if observed_identity != expected_identity:
                        raise SampleError(
                            f"{role} PID {pid} no longer identifies the initialized process")
            exit_codes[role] = None if code == STILL_ACTIVE else code
        deadline = time.monotonic() + timeout_seconds
        while time.monotonic() < deadline and any(value is None for value in exit_codes.values()):
            for role, handle in handles.items():
                if exit_codes[role] is not None:
                    continue
                code = _read_exit_code_from_handle(
                    kernel32, handle, pids[role])
                if code != STILL_ACTIVE:
                    exit_codes[role] = code
            if any(value is None for value in exit_codes.values()):
                time.sleep(0.25)
        return exit_codes
    finally:
        for handle in handles.values():
            kernel32.CloseHandle(handle)


def record_termination(document: dict[str, Any], timeout_seconds: float,
                       normal_exit_observed: bool,
                       waiter: Callable[
                           [dict[str, int], dict[str, dict[str, Any]], float],
                           dict[str, Optional[int]],
                       ] = wait_for_exit) -> dict[str, Any]:
    roles = document.get("roles")
    if not isinstance(roles, dict):
        raise SampleError("resource evidence roles object is missing")
    if (isinstance(timeout_seconds, bool) or
            not isinstance(timeout_seconds, (int, float)) or
            not math.isfinite(timeout_seconds) or
            not 0 < timeout_seconds <= MAX_WAIT_SECONDS):
        raise SampleError(
            f"timeout_seconds must be finite and between 0 and {MAX_WAIT_SECONDS:g}")
    if not isinstance(normal_exit_observed, bool):
        raise SampleError("normal_exit_observed must be a boolean operator attestation")
    if any(not isinstance(roles.get(role), dict) for role in ("host", "client")):
        raise SampleError("both role documents are required")
    pids = _validate_role_pids({
        role: roles[role].get("pid") for role in ("host", "client")
    })
    identities = _validate_role_identities({
        role: roles[role].get("process_identity")
        for role in ("host", "client")
    })
    sampled_cycles = {
        role: _validate_existing_samples(roles[role].get("samples"), role)
        for role in ("host", "client")
    }
    codes = waiter(pids, identities, timeout_seconds)
    if not isinstance(codes, dict) or set(codes) != {"host", "client"} or any(
            code is not None and (
                not isinstance(code, int) or isinstance(code, bool) or
                not 0 <= code <= MAX_WINDOWS_PID)
            for code in codes.values()):
        raise SampleError("exit waiter returned an invalid exit-code mapping")
    for role in ("host", "client"):
        code = codes.get(role)
        roles[role]["termination"] = {
            "observed": code is not None,
            "exit_code": code,
            # The sampler cannot infer this from an exit code.  It is false only
            # when the operator explicitly says the normal UI exit was observed.
            "forced": False if normal_exit_observed and code is not None else None,
        }
    completed = (
        normal_exit_observed and
        all(codes.get(role) == 0 for role in ("host", "client")) and
        all(sampled_cycles[role] == set(range(11)) for role in ("host", "client"))
    )
    document["deadlock_watchdog"] = {
        "status": "passed" if completed else (
            "failed" if any(code is None for code in codes.values()) else "unproven"),
        "scope": "ten_cycle_sequence",
        "timeout_seconds": timeout_seconds,
        "observed_exit_codes": codes,
    }
    document["updated_utc"] = _utc_now()
    return document


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Read-only, atomic M6 process resource sampler")
    subparsers = parser.add_subparsers(dest="command", required=True)

    initialize = subparsers.add_parser("init")
    initialize.add_argument("--output", required=True, type=pathlib.Path)
    initialize.add_argument("--run-id", required=True)
    initialize.add_argument("--host-pid", required=True, type=int)
    initialize.add_argument("--client-pid", required=True, type=int)
    initialize.add_argument("--max-private-bytes-growth", required=True, type=int)
    initialize.add_argument("--max-working-set-bytes-growth", required=True, type=int)
    initialize.add_argument("--max-handle-count-growth", required=True, type=int)

    sample = subparsers.add_parser("sample")
    sample.add_argument("--output", required=True, type=pathlib.Path)
    sample.add_argument("--cycle", required=True, type=int)
    sample.add_argument("--phase", required=True)

    wait = subparsers.add_parser("wait-exit")
    wait.add_argument("--output", required=True, type=pathlib.Path)
    wait.add_argument("--timeout-seconds", required=True, type=float)
    wait.add_argument(
        "--normal-exit-observed", action="store_true",
        help="operator explicitly observed normal UI exits; never inferred from exit code")
    return parser


def main(argv: Optional[list[str]] = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        if args.command == "init":
            if args.output.exists():
                raise SampleError("refusing to replace an existing resource evidence file")
            pids = {"host": args.host_pid, "client": args.client_pid}
            identities = {
                role: read_process_identity(pid) for role, pid in pids.items()
            }
            document = initialize_document(
                args.run_id, args.host_pid, args.client_pid,
                args.max_private_bytes_growth,
                args.max_working_set_bytes_growth,
                args.max_handle_count_growth, identities)
        elif args.command == "sample":
            document = append_sample(
                _read_document(args.output), args.cycle, args.phase)
        else:
            document = record_termination(
                _read_document(args.output), args.timeout_seconds,
                args.normal_exit_observed)
        _atomic_write(args.output, document)
        json.dump({
            "ok": True, "command": args.command,
            "output": str(args.output.resolve()),
        }, sys.stdout, sort_keys=True)
        sys.stdout.write("\n")
        return 0
    except (SampleError, OSError, UnicodeError, ValueError, RecursionError) as error:
        json.dump({"ok": False, "error": str(error)}, sys.stderr, sort_keys=True)
        sys.stderr.write("\n")
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
