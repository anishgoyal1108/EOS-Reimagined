#!/usr/bin/env python3
"""Fail-closed, offline semantic validator for a RoR2 M6 capture.

The controller intentionally treats files as opaque.  This tool is the separate
semantic layer: it reads a *stopped* or finalized capture, correlates the paired
proxy streams, and emits a machine-readable report for the thirteen items in
the authoritative M6 definition of done.

Trace records, profile-bound process-exit artifacts, and explicitly supplied
resource/safety evidence are semantic inputs. PNG names or presence are never
interpreted as UI facts. Missing legacy evidence remains ``unproven``; missing
or contradictory detector/Release safety evidence fails closed.
"""

from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import math
import ntpath
import os
import pathlib
import re
import stat
import sys
import tempfile
from dataclasses import dataclass, field
from typing import Any, Iterable, Optional


SCHEMA_VERSION = 1
REQUIRED_CYCLES = 10
STATUS_PASSED = "passed"
STATUS_FAILED = "failed"
STATUS_UNPROVEN = "unproven"
MAX_JSONL_RECORD_BYTES = 4 * 1024 * 1024
MAX_JSON_DOCUMENT_BYTES = 64 * 1024 * 1024
MAX_JSON_NESTING = 128
MAX_DETAIL_SEMANTIC_KEYS = 50_000
MAX_LIFECYCLE_EVENTS = 1_000_000
MAX_WINDOWS_PID = 0xFFFFFFFF
MAX_ASAN_LOG_BYTES = 64 * 1024 * 1024
ASAN_DETECTOR_CONTRACT = "asan_dynamic_native_log_v1"
ASAN_RUNTIME_BASENAME = "clang_rt.asan_dynamic-x86_64.dll"
ASAN_EXECUTION_PROFILE = "asan_instrumented_v1"
RELEASE_EXECUTION_PROFILE = "release_uninstrumented_v1"
RELEASE_LAUNCHER_MODE = "emulator_proxy_dual_direct_release"
RELEASE_DETECTOR_CONTRACT = "none"
RELEASE_MEMORY_SAFETY_CONTRACT = "external_process_resource_sampling_v1"
EXTERNAL_SAFETY_CONTRACT = "ror2_m6_external_safety_evidence_v1"
EXIT_RECONCILIATION_CONTRACT = (
    "ror2_m6_launcher_retained_exit_reconciliation_v1")
EXIT_RECONCILIATION_MAX_SECONDS = 3600
ASAN_INITIALIZATION_MARKER = b"AddressSanitizer Init done"
ASAN_FINDING_MARKERS = (
    b"ERROR: AddressSanitizer",
    b"SUMMARY: AddressSanitizer",
    b"LeakSanitizer",
    b"DEADLYSIGNAL",
    b"Sanitizer CHECK failed",
    b"ABORTING",
)

# These are the fixed M6 controller pins from ror2_m6_controller.py.  Keeping
# them explicit makes an evidence report fail if it is analyzed by a validator
# built for a different controller/binary contract.
EXPECTED_LAUNCHER_SHA256 = (
    "C5C4B9FD2A00FB22D1348582186E5F66D7051E36408F6AE8F001669F6B6F59F6")
EXPECTED_LAUNCHER_BYTE_COUNT = 240128
EXPECTED_CONTROLLER_SHA256 = {
    "genuine": "2DA698F28C0F73ADBF420321D8AA3D7DB20A64BFCC74FE2947284E4A012206A8",
    "emulator": "CDD48003CC6B29DB5F351646AF6CC2C6C4071C48F98F20E97DD9EDD8A4762489",
    "proxy": "955A154328B4C30E44072E14180777EBDF0CF55F77068B4137756FE0AE642E59",
    "launcher": EXPECTED_LAUNCHER_SHA256,
    "asan_runtime": "D7CB4DA3BAC32D7D3AF185BE4703F90F7B46C329F35BA095A47B872BF0B92220",
}
EXPECTED_RELEASE_CONTROLLER_SHA256 = {
    "genuine": EXPECTED_CONTROLLER_SHA256["genuine"],
    "emulator": "CCFF0B2327E818386D2B8CB99B1E0613689487C73D4FEC9777EC372E54F78E05",
    "proxy": EXPECTED_CONTROLLER_SHA256["proxy"],
    "launcher": EXPECTED_LAUNCHER_SHA256,
}
EXPECTED_UNINSTRUMENTED_LOBBY_NODE_SHA256 = (
    "9C2F3B1F7B11394A6A30E921824D7AE36348DD9CFD0D9A5B15628B017E0D025D")
EXPECTED_UAF_CANARY_SHA256 = (
    "F3E76E1D9A65C7584DB75A4811FC5E18F82EFECFDB48D41E57516AB4B35E50DA")

# The immediately preceding geometry launcher remains readable as historical
# schema-v2 ASan evidence. It cannot be promoted as the current launcher.
PREVIOUS_SCHEMA_V2_CONTROLLER_SHA256 = {
    **EXPECTED_CONTROLLER_SHA256,
    "launcher": "B180ACD853364DB580488E64F293B7B76CBB75033191CB6DA43EAA8CF84482AB",
}
PREVIOUS_SCHEMA_V2_LAUNCHER_BYTE_COUNT = 229376

# Finalized schema-v2 diagnostic captures from the immediately preceding launcher remain
# recognizable. They cannot acquire a native-detector pass under the newer, stricter geometry
# contract, but are kept readable as historical unproven evidence rather than being relabeled as
# tampered solely because the current launcher's provenance changed.
LEGACY_SCHEMA_V2_CONTROLLER_SHA256 = {
    **EXPECTED_CONTROLLER_SHA256,
    "launcher": "03769568DE20DF0DCE7979372FF290A5CF031CDACB70FDA54C3B68EC684015A7",
}
LEGACY_SCHEMA_V2_LAUNCHER_BYTE_COUNT = 214016

# Schema-v1 captures remain readable under their original fixed contract, but can never acquire a
# native-detector pass. They predate the process-local ASan runtime/log/exit-marker chain.
LEGACY_CONTROLLER_SHA256 = {
    "genuine": "2DA698F28C0F73ADBF420321D8AA3D7DB20A64BFCC74FE2947284E4A012206A8",
    "emulator": "48AF7469BF75275089C0A4D408E013EDC3A0FD4DB6B15D2BE5984ABAFB8E60E0",
    "proxy": "955A154328B4C30E44072E14180777EBDF0CF55F77068B4137756FE0AE642E59",
    "launcher": "D2F0321B34518533743322C057704403881F8B00874260A443A65086560A8FA2",
}

ASYNC_FUNCTIONS = {
    "EOS_Lobby_CreateLobby",
    "EOS_Lobby_DestroyLobby",
    "EOS_Lobby_HardMuteMember",
    "EOS_Lobby_JoinLobby",
    "EOS_Lobby_JoinLobbyById",
    "EOS_Lobby_JoinRTCRoom",
    "EOS_Lobby_KickMember",
    "EOS_Lobby_LeaveLobby",
    "EOS_Lobby_LeaveRTCRoom",
    "EOS_Lobby_PromoteMember",
    "EOS_Lobby_QueryInvites",
    "EOS_Lobby_RejectInvite",
    "EOS_Lobby_SendInvite",
    "EOS_Lobby_UpdateLobby",
    "EOS_LobbySearch_Find",
}

DETAIL_FUNCTIONS = {
    "EOS_Lobby_CopyLobbyDetailsHandle",
    "EOS_Lobby_CreateLobbySearch",
    "EOS_LobbySearch_GetSearchResultCount",
    "EOS_LobbySearch_CopySearchResultByIndex",
    "EOS_LobbyDetails_CopyInfo",
    "EOS_LobbyDetails_GetAttributeCount",
    "EOS_LobbyDetails_CopyAttributeByIndex",
    "EOS_LobbyDetails_CopyAttributeByKey",
    "EOS_LobbyDetails_GetMemberCount",
    "EOS_LobbyDetails_GetMemberByIndex",
}

ATTRIBUTE_FUNCTIONS = {
    "EOS_LobbyDetails_CopyAttributeByIndex",
    "EOS_LobbyDetails_CopyAttributeByKey",
}

NOTIFICATION_FUNCTIONS = {
    "EOS_Lobby_AddNotifyLobbyUpdateReceived",
    "EOS_Lobby_AddNotifyLobbyMemberUpdateReceived",
    "EOS_Lobby_AddNotifyLobbyMemberStatusReceived",
}

LIFECYCLE_FUNCTIONS = {
    "EOS_Initialize",
    "EOS_Platform_Release",
    "EOS_Shutdown",
}

RETAINED_FUNCTIONS = (
    ASYNC_FUNCTIONS | DETAIL_FUNCTIONS | NOTIFICATION_FUNCTIONS |
    LIFECYCLE_FUNCTIONS
)
RETURN_BOUND_FUNCTIONS = RETAINED_FUNCTIONS - {"EOS_Initialize"}

PUID_RE = re.compile(r"^puid#[0-9a-f]{16,64}$")
LOBBY_RE = re.compile(r"^lobby#[0-9a-f]{16,64}$")
HANDLE_RE = re.compile(r"^(?:search|details)#[0-9a-f]{16,64}$")
ATTRIBUTE_HMAC_RE = re.compile(r"^attr#[0-9a-f]{32}$")
TRACE_LABEL_RE = re.compile(r"^[A-Za-z0-9._-]{1,64}$")
IDENTITY_NAMESPACE_RE = re.compile(r"^identity#[0-9a-f]{32}$")
FUNCTION_RE = re.compile(r"^[A-Za-z][A-Za-z0-9_]{0,127}$")
ROTATED_TRACE_RE = re.compile(r"^trace\.([1-9]|[1-5][0-9]|6[0-4])\.jsonl$")
PROXY_DIRECTIONS = {
    "call", "return", "callback", "notification",
    "proxy_error", "proxy_lifecycle",
}
CRASH_BYTES_RE = re.compile(
    rb"(?:\bcrash!!!|\baccess violation\b|\bunhandled exception\b|"
    rb"\bfatal error in\b)", re.IGNORECASE)


class EvidenceError(RuntimeError):
    """An operational error that prevents producing a meaningful report."""


def _status(items: Iterable[str]) -> str:
    values = list(items)
    if any(value == STATUS_FAILED for value in values):
        return STATUS_FAILED
    if values and all(value == STATUS_PASSED for value in values):
        return STATUS_PASSED
    return STATUS_UNPROVEN


def _criterion(identifier: str, status: str, reason: str,
               evidence: Optional[list[dict[str, Any]]] = None,
               **extra: Any) -> dict[str, Any]:
    result: dict[str, Any] = {
        "criterion": identifier,
        "status": status,
        "reason": reason,
        "evidence": evidence or [],
    }
    result.update(extra)
    return result


def _event_ref(role: str, event: Optional[dict[str, Any]],
               observation: str) -> dict[str, Any]:
    result: dict[str, Any] = {"role": role, "observation": observation}
    if event:
        result["event_id"] = event.get("event_id")
        result["order"] = event.get("order")
        result["time_us"] = event.get("time_us")
        result["function"] = event.get("function")
        result["direction"] = event.get("direction")
    return result


def _success(event: Optional[dict[str, Any]]) -> bool:
    if not event:
        return False
    result = event.get("result")
    if isinstance(result, bool):
        return False
    if isinstance(result, int):
        return result == 0
    if isinstance(result, str):
        return result in {"EOS_Success", "0"}
    if isinstance(result, dict):
        has_code = "code" in result
        has_name = "name" in result
        code = result.get("code")
        code_success = isinstance(code, int) and not isinstance(code, bool) and code == 0
        name_success = result.get("name") == "EOS_Success"
        return has_code and has_name and code_success and name_success
    return False


def _safe(event: Optional[dict[str, Any]]) -> dict[str, Any]:
    value = event.get("safe") if event else None
    return value if isinstance(value, dict) else {}


def _valid_puid(value: Any) -> bool:
    return isinstance(value, str) and bool(PUID_RE.fullmatch(value))


def _valid_lobby(value: Any) -> bool:
    return isinstance(value, str) and bool(LOBBY_RE.fullmatch(value))


def _valid_handle(value: Any) -> bool:
    return isinstance(value, str) and bool(HANDLE_RE.fullmatch(value))


def _read_stable_bytes(path: pathlib.Path, description: str,
                       maximum: int = MAX_JSON_DOCUMENT_BYTES) -> bytes:
    try:
        if not path.is_file():
            raise EvidenceError(f"missing {description}: {path}")
        if path.is_symlink():
            raise EvidenceError(f"{description} must not be a symlink: {path}")
        before = path.stat()
        if before.st_size > maximum:
            raise EvidenceError(
                f"{description} exceeds the {maximum}-byte input limit: {path}")
        with path.open("rb") as stream:
            content = stream.read(maximum + 1)
        if len(content) > maximum:
            raise EvidenceError(
                f"{description} exceeds the {maximum}-byte input limit: {path}")
        after = path.stat()
    except EvidenceError:
        raise
    except OSError as error:
        raise EvidenceError(f"could not read {description} {path}: {error}") from error
    if (before.st_size != after.st_size or before.st_mtime_ns != after.st_mtime_ns or
            len(content) != before.st_size):
        raise EvidenceError(f"{description} changed while it was being analyzed: {path}")
    return content


def _bounded_jsonl_records(stream: Any, consume: Any) -> Iterable[tuple[int, Optional[bytes]]]:
    line_number = 0
    while True:
        first = stream.readline(MAX_JSONL_RECORD_BYTES + 1)
        if not first:
            return
        line_number += 1
        consume(first)
        oversized = len(first) > MAX_JSONL_RECORD_BYTES
        terminated = first.endswith(b"\n")
        while not terminated:
            chunk = stream.readline(MAX_JSONL_RECORD_BYTES + 1)
            if not chunk:
                break
            consume(chunk)
            oversized = True
            terminated = chunk.endswith(b"\n")
        yield line_number, None if oversized else first


def _json_nesting_ok(content: bytes) -> bool:
    depth = 0
    in_string = False
    escaped = False
    for value in content:
        if in_string:
            if escaped:
                escaped = False
            elif value == 0x5C:  # backslash
                escaped = True
            elif value == 0x22:  # quote
                in_string = False
            continue
        if value == 0x22:
            in_string = True
        elif value in (0x5B, 0x7B):  # [ {
            depth += 1
            if depth > MAX_JSON_NESTING:
                return False
        elif value in (0x5D, 0x7D):  # ] }
            depth -= 1
    return True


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


def _json_object(content: bytes, path: pathlib.Path,
                 description: str) -> dict[str, Any]:
    if len(content) > MAX_JSON_DOCUMENT_BYTES:
        raise EvidenceError(
            f"{description} exceeds the {MAX_JSON_DOCUMENT_BYTES}-byte JSON limit: {path}")
    if not _json_nesting_ok(content):
        raise EvidenceError(
            f"{description} exceeds the {MAX_JSON_NESTING}-level JSON nesting limit: {path}")
    try:
        value = _strict_json_loads(content)
    except (UnicodeError, ValueError, RecursionError) as error:
        raise EvidenceError(f"could not read {description} {path}: {error}") from error
    if not isinstance(value, dict):
        raise EvidenceError(f"{description} must be a JSON object: {path}")
    return value


def _read_json(path: pathlib.Path, description: str) -> dict[str, Any]:
    return _json_object(_read_stable_bytes(path, description), path, description)


@dataclass
class ParsedProxy:
    role: str
    path: pathlib.Path
    records: list[dict[str, Any]] = field(default_factory=list)
    errors: list[str] = field(default_factory=list)
    warnings: list[str] = field(default_factory=list)
    proxy_errors: list[dict[str, Any]] = field(default_factory=list)
    run_ids: set[str] = field(default_factory=set)
    instance_ids: set[str] = field(default_factory=set)
    namespaces: set[str] = field(default_factory=set)
    pairing_values: set[bool] = field(default_factory=set)
    pids: set[int] = field(default_factory=set)
    event_count: int = 0
    sha256: str = ""
    byte_count: int = 0
    stable_during_read: bool = True
    needed_ticks: set[int] = field(default_factory=set)
    tick_windows: dict[int, tuple[int, int, bool]] = field(default_factory=dict)

    def matching(self, function: str, direction: Optional[str] = None) -> list[dict[str, Any]]:
        return [record for record in self.records
                if record.get("function") == function and
                (direction is None or record.get("direction") == direction)]


@dataclass
class ParsedLifecycle:
    role: str
    path: pathlib.Path
    errors: list[str] = field(default_factory=list)
    warnings: list[str] = field(default_factory=list)
    pids: set[int] = field(default_factory=set)
    instances: set[str] = field(default_factory=set)
    run_starts: int = 0
    shutdowns: int = 0
    login_puids: set[str] = field(default_factory=set)
    login_failures: int = 0
    explicit_error_events: list[dict[str, Any]] = field(default_factory=list)
    leave_records: list[dict[str, Any]] = field(default_factory=list)
    lobby_terminals: list[dict[str, Any]] = field(default_factory=list)
    event_count: int = 0
    sha256: str = ""
    byte_count: int = 0
    stable_during_read: bool = True
    input_files: list[dict[str, Any]] = field(default_factory=list)


def _open_stable(path: pathlib.Path) -> tuple[os.stat_result, Any]:
    try:
        if not path.is_file():
            raise FileNotFoundError(path)
        if path.is_symlink():
            raise EvidenceError(f"evidence input must not be a symlink: {path}")
        before = path.stat()
        return before, path.open("rb")
    except (EvidenceError, FileNotFoundError):
        raise
    except OSError as error:
        raise EvidenceError(f"could not open evidence input {path}: {error}") from error


def _lifecycle_segments(live_path: pathlib.Path) -> tuple[list[pathlib.Path], list[str]]:
    errors: list[str] = []
    rotated: dict[int, pathlib.Path] = {}
    try:
        candidates = list(live_path.parent.glob("trace.*.jsonl"))
    except OSError as error:
        raise EvidenceError(
            f"could not enumerate lifecycle segments in {live_path.parent}: {error}") from error
    for candidate in candidates:
        match = ROTATED_TRACE_RE.fullmatch(candidate.name)
        if not match:
            errors.append(f"unexpected lifecycle segment name: {candidate.name}")
            continue
        rotated[int(match.group(1))] = candidate
    if rotated and set(rotated) != set(range(1, max(rotated) + 1)):
        errors.append("rotated lifecycle segment numbering is incomplete")
    # trace.1 is newest; the highest suffix is the oldest retained segment.
    paths = [rotated[index] for index in sorted(rotated, reverse=True)]
    paths.append(live_path)
    return paths, errors


def _parse_proxy(path: pathlib.Path, role: str) -> ParsedProxy:
    parsed = ParsedProxy(role=role, path=path)
    try:
        before, stream = _open_stable(path)
    except FileNotFoundError:
        parsed.errors.append(f"missing proxy trace: {path}")
        return parsed

    digest = hashlib.sha256()
    previous_file_order: Optional[int] = None
    # A bitset preserves exact duplicate/completeness checks without retaining
    # millions of Python integers for multi-gigabyte RoR2 traces.
    seen_order_bits = bytearray()
    seen_order_count = 0
    minimum_order: Optional[int] = None
    maximum_order = 0
    inversion_count = 0
    detail_records: dict[str, tuple[dict[str, Any], dict[str, Any]]] = {}
    detail_overflow = False
    search_generations: dict[str, int] = {}
    unmatched_calls: dict[str, dict[str, Any]] = {}
    early_returns: dict[str, list[dict[str, Any]]] = {}
    tick_calls: dict[int, dict[str, Any]] = {}
    early_tick_returns: dict[int, list[dict[str, Any]]] = {}
    closed_tick_cache: dict[int, tuple[int, int, bool]] = {}
    invalid_relevant_ticks: set[int] = set()

    def bind_return(call: dict[str, Any], returned: dict[str, Any]) -> None:
        if (call.get("correlation_id") != call.get("event_id") or
                returned.get("correlation_id") != call.get("event_id") or
                returned.get("request_order") != call.get("order") or
                returned.get("function") != call.get("function") or
                returned.get("order", 0) <= call.get("order", 0)):
            parsed.errors.append(
                f"misbound call/return at proxy orders "
                f"{call.get('order')}/{returned.get('order')}")

    def complete_tick(call: dict[str, Any], returned: dict[str, Any]) -> None:
        tick_order = call.get("order")
        return_order = returned.get("order")
        valid = bool(
            isinstance(tick_order, int) and isinstance(return_order, int) and
            call.get("correlation_id") == call.get("event_id") and
            returned.get("correlation_id") == call.get("event_id") and
            returned.get("request_order") == tick_order and
            returned.get("tick_order") == tick_order and
            return_order > tick_order)
        window = (tick_order, return_order, valid)
        if tick_order in parsed.needed_ticks:
            parsed.tick_windows[tick_order] = window
            if not valid and tick_order not in invalid_relevant_ticks:
                invalid_relevant_ticks.add(tick_order)
                parsed.errors.append(f"malformed Tick return for relevant Tick {tick_order}")
            return
        closed_tick_cache[tick_order] = window
        # A callback can be written after its enclosing Tick return even though
        # its assigned order is between the Tick call and return.  Preserve a
        # bounded recent window so physical JSONL write inversions do not become
        # false semantic failures on multi-threaded traces.
        if len(closed_tick_cache) > 4096:
            closed_tick_cache.pop(next(iter(closed_tick_cache)))
    def consume_proxy_bytes(chunk: bytes) -> None:
        digest.update(chunk)
        parsed.byte_count += len(chunk)

    with stream:
        for line_number, raw in _bounded_jsonl_records(stream, consume_proxy_bytes):
            if raw is None:
                parsed.errors.append(
                    f"proxy JSONL record exceeds {MAX_JSONL_RECORD_BYTES} bytes at line "
                    f"{line_number}")
                continue
            if not raw.strip():
                parsed.errors.append(f"blank JSONL record at line {line_number}")
                continue
            if not _json_nesting_ok(raw):
                parsed.errors.append(
                    f"proxy JSONL record exceeds {MAX_JSON_NESTING} nesting levels at line "
                    f"{line_number}")
                continue
            try:
                event = _strict_json_loads(raw)
            except (UnicodeError, ValueError, RecursionError) as error:
                parsed.errors.append(
                    f"malformed proxy JSONL at line {line_number}: {error}")
                continue
            if not isinstance(event, dict):
                parsed.errors.append(
                    f"proxy record at line {line_number} is not an object")
                continue
            parsed.event_count += 1
            order = event.get("order")
            if not isinstance(order, int) or isinstance(order, bool) or order <= 0:
                parsed.errors.append(
                    f"invalid proxy order at line {line_number}: {order!r}")
                continue
            # No valid order can exceed the number of minimally sized records
            # that fit in the file.  This also prevents a corrupt value from
            # forcing an unbounded bitset allocation.
            if order > before.st_size // 64 + 1:
                parsed.errors.append(
                    f"implausible proxy order {order} at line {line_number}")
                continue
            byte_index = order >> 3
            if byte_index >= len(seen_order_bits):
                target_size = ((byte_index + 1 + 65535) // 65536) * 65536
                seen_order_bits.extend(b"\0" * (target_size - len(seen_order_bits)))
            mask = 1 << (order & 7)
            if seen_order_bits[byte_index] & mask:
                parsed.errors.append(f"duplicate proxy order {order} at line {line_number}")
            else:
                seen_order_bits[byte_index] |= mask
                seen_order_count += 1
                minimum_order = order if minimum_order is None else min(minimum_order, order)
                maximum_order = max(maximum_order, order)
            # A record obtains its order before rendering and acquiring the output
            # mutex, so two producer threads can appear in a different file order.
            # Uniqueness/completeness, not physical line order, is authoritative.
            if previous_file_order is not None and order < previous_file_order:
                inversion_count += 1
                if inversion_count <= 20:
                    parsed.warnings.append(
                        f"cross-thread file order inversion {previous_file_order}->{order}")
            previous_file_order = order

            run_id = event.get("run_id")
            instance_id = event.get("instance_id")
            namespace = event.get("identity_namespace")
            pairing = event.get("pairing_ready")
            pid = event.get("pid")
            direction = event.get("direction")
            function = event.get("function")
            event_id = event.get("event_id")
            correlation_id = event.get("correlation_id")
            request_order = event.get("request_order")
            tick_order = event.get("tick_order")
            schema_issues = []
            if not isinstance(run_id, str) or not TRACE_LABEL_RE.fullmatch(run_id):
                schema_issues.append("run_id")
            if not isinstance(instance_id, str) or not TRACE_LABEL_RE.fullmatch(instance_id):
                schema_issues.append("instance_id")
            if (not isinstance(namespace, str) or
                    not IDENTITY_NAMESPACE_RE.fullmatch(namespace)):
                schema_issues.append("identity_namespace")
            if not isinstance(pairing, bool):
                schema_issues.append("pairing_ready")
            if (not isinstance(pid, int) or isinstance(pid, bool) or
                    not 0 < pid <= MAX_WINDOWS_PID):
                schema_issues.append("pid")
            if (not isinstance(event.get("time_us"), int) or
                    isinstance(event.get("time_us"), bool) or event.get("time_us") <= 0):
                schema_issues.append("time_us")
            if (not isinstance(event.get("thread"), int) or
                    isinstance(event.get("thread"), bool) or event.get("thread") <= 0):
                schema_issues.append("thread")
            if not isinstance(direction, str) or direction not in PROXY_DIRECTIONS:
                schema_issues.append("direction")
            if not isinstance(function, str) or not FUNCTION_RE.fullmatch(function):
                schema_issues.append("function")
            if not isinstance(event.get("safe"), dict):
                schema_issues.append("safe")
            if correlation_id is not None and not isinstance(correlation_id, str):
                schema_issues.append("correlation_id")
            for field_name in ("ApiVersion", "result"):
                field_value = event.get(field_name)
                if field_value is not None and (
                        not isinstance(field_value, int) or isinstance(field_value, bool)):
                    schema_issues.append(field_name)
            for field_name, field_value in (
                    ("request_order", request_order), ("tick_order", tick_order)):
                if field_value is not None and (
                        not isinstance(field_value, int) or isinstance(field_value, bool) or
                        field_value <= 0):
                    schema_issues.append(field_name)
            if event.get("local_user") is not None and not isinstance(
                    event.get("local_user"), str):
                schema_issues.append("local_user")
            expected_id = (
                f"{run_id}/{instance_id}:{order}"
                if isinstance(run_id, str) and isinstance(instance_id, str) else None)
            if not isinstance(event_id, str) or event_id != expected_id:
                schema_issues.append("event_id")
            if direction == "call" and correlation_id != expected_id:
                schema_issues.append("correlation_id")
            elif direction in {"return", "callback", "notification"}:
                expected_correlation = (
                    f"{run_id}/{instance_id}:{request_order}"
                    if (isinstance(run_id, str) and isinstance(instance_id, str) and
                        isinstance(request_order, int) and not isinstance(request_order, bool))
                    else None)
                if request_order is None:
                    schema_issues.append("request_order")
                if correlation_id != expected_correlation:
                    schema_issues.append("correlation_id")
            if schema_issues:
                parsed.errors.append(
                    f"invalid proxy schema at order {order}: " +
                    ", ".join(sorted(set(schema_issues))))
                continue

            parsed.run_ids.add(run_id)
            parsed.instance_ids.add(instance_id)
            parsed.namespaces.add(namespace)
            parsed.pairing_values.add(pairing)
            parsed.pids.add(pid)

            # Only wrappers in the semantic retention set are guaranteed by
            # this proxy contract to emit a matching return.  Other SDK helper
            # wrappers (for example ProductUserId_FromString) are call-only.
            if direction == "call" and function in RETURN_BOUND_FUNCTIONS:
                if event_id in unmatched_calls:
                    parsed.errors.append(f"duplicate active call event_id at order {order}")
                unmatched_calls[event_id] = event
                early = early_returns.pop(event_id, [])
                if len(early) > 1:
                    parsed.errors.append(
                        f"duplicate returns precede call event_id at order {order}")
                for returned in early:
                    bind_return(event, returned)
                    unmatched_calls.pop(event_id, None)
            elif direction == "return" and function in RETURN_BOUND_FUNCTIONS:
                call = unmatched_calls.pop(correlation_id, None)
                if call is not None:
                    bind_return(call, event)
                else:
                    early_returns.setdefault(correlation_id, []).append(event)

            if direction == "call" and function == "EOS_LobbySearch_Find":
                search_handle = _safe(event).get("search_handle")
                if isinstance(search_handle, str):
                    search_generations[search_handle] = (
                        search_generations.get(search_handle, 0) + 1)

            if direction == "call" and function == "EOS_Platform_Tick":
                tick_calls[order] = event
                preceding = early_tick_returns.pop(order, [])
                if len(preceding) > 1:
                    parsed.errors.append(
                        f"duplicate Tick returns precede Tick call {order}")
                for returned in preceding:
                    complete_tick(event, returned)
                if preceding:
                    tick_calls.pop(order, None)
            elif direction in {"callback", "notification"}:
                tick_order = event.get("tick_order")
                if isinstance(tick_order, int):
                    parsed.needed_ticks.add(tick_order)
                    cached = closed_tick_cache.pop(tick_order, None)
                    if cached is not None:
                        parsed.tick_windows[tick_order] = cached
                        if not cached[2] and tick_order not in invalid_relevant_ticks:
                            invalid_relevant_ticks.add(tick_order)
                            parsed.errors.append(
                                f"malformed Tick return for relevant Tick {tick_order}")
            elif direction == "return" and function == "EOS_Platform_Tick":
                active_call = tick_calls.pop(request_order, None)
                if active_call is None:
                    early_tick_returns.setdefault(request_order, []).append(event)
                else:
                    complete_tick(active_call, event)

            if direction == "proxy_error":
                parsed.proxy_errors.append(event)
                parsed.records.append(event)
            elif function in DETAIL_FUNCTIONS:
                # RoR2 polls identical detail snapshots every frame.  Keep the
                # first and last occurrence of each exact semantic return so a
                # multi-gigabyte trace remains bounded while still preserving
                # pre/post state boundaries for each run-keyed handle/lobby.
                if direction == "return":
                    semantic_key = json.dumps({
                        "function": function,
                        "result": event.get("result"),
                        "safe": _safe(event),
                        # Search handles can be reused.  A Find generation keeps
                        # identical count/copy/info values from distinct Find
                        # windows separate while still compacting frame polls.
                        "search_generation": search_generations.get(
                            _safe(event).get("search_handle"), 0),
                    }, sort_keys=True, separators=(",", ":"), ensure_ascii=False)
                    existing = detail_records.get(semantic_key)
                    if existing:
                        detail_records[semantic_key] = (existing[0], event)
                    elif len(detail_records) < MAX_DETAIL_SEMANTIC_KEYS:
                        detail_records[semantic_key] = (event, event)
                    elif not detail_overflow:
                        detail_overflow = True
                        parsed.errors.append(
                            "detail semantic cardinality exceeded the bounded analyzer limit")
            elif function in RETAINED_FUNCTIONS:
                parsed.records.append(event)

    parsed.sha256 = digest.hexdigest().upper()
    after = path.stat()
    parsed.stable_during_read = (
        before.st_size == after.st_size and
        before.st_mtime_ns == after.st_mtime_ns and
        parsed.byte_count == before.st_size
    )
    if not parsed.stable_during_read:
        parsed.errors.append("proxy trace changed while it was being analyzed")
    if inversion_count > 20:
        parsed.warnings.append(
            f"{inversion_count - 20} additional cross-thread file order inversions omitted")
    if seen_order_count:
        if minimum_order != 1 or seen_order_count != maximum_order:
            parsed.errors.append(
                "proxy order domain is incomplete; at least one completed record is missing")
    if unmatched_calls:
        parsed.errors.append(
            f"{len(unmatched_calls)} proxy call(s) have no exactly bound return")
    if early_returns:
        parsed.errors.append(
            f"{sum(len(items) for items in early_returns.values())} proxy return(s) are orphaned")
    for first, last in detail_records.values():
        parsed.records.append(first)
        if last.get("event_id") != first.get("event_id"):
            parsed.records.append(last)
    parsed.records.sort(key=lambda record: record.get("order", 0))
    retained_calls_by_order = {
        record.get("order"): record for record in parsed.records
        if record.get("direction") == "call"
    }
    notification_returns_by_correlation: dict[str, list[dict[str, Any]]] = {}
    for candidate in parsed.records:
        if (candidate.get("direction") == "return" and
                candidate.get("function") in NOTIFICATION_FUNCTIONS):
            notification_returns_by_correlation.setdefault(
                candidate.get("correlation_id"), []).append(candidate)
    for record in parsed.records:
        if record.get("direction") in {"callback", "notification"}:
            tick_order = record.get("tick_order")
            tick_window = parsed.tick_windows.get(tick_order)
            record["_tick_proof"] = bool(
                tick_window and tick_window[2] and
                tick_window[0] < record.get("order", 0) < tick_window[1]
            )
            if record.get("function") in ASYNC_FUNCTIONS | NOTIFICATION_FUNCTIONS:
                initiating = retained_calls_by_order.get(record.get("request_order"))
                if (not initiating or
                        initiating.get("function") != record.get("function") or
                        initiating.get("event_id") != record.get("correlation_id") or
                        initiating.get("order", 0) >= record.get("order", 0)):
                    parsed.errors.append(
                        f"orphan or misbound {record.get('direction')} at proxy order "
                        f"{record.get('order')}")
        if (record.get("direction") == "notification" and
                record.get("function") in NOTIFICATION_FUNCTIONS):
            request_order = record.get("request_order")
            candidate_call = retained_calls_by_order.get(request_order)
            calls = [candidate_call] if (
                candidate_call and
                candidate_call.get("function") == record.get("function")) else []
            returns = notification_returns_by_correlation.get(
                record.get("correlation_id"), [])
            notification_id = _safe(returns[0]).get("notification_id") if len(returns) == 1 else None
            record["_registration_proof"] = bool(
                len(calls) == 1 and len(returns) == 1 and
                calls[0].get("event_id") == record.get("correlation_id") and
                calls[0].get("correlation_id") == calls[0].get("event_id") and
                returns[0].get("request_order") == calls[0].get("order") and
                calls[0].get("order", 0) < returns[0].get("order", 0) <
                record.get("order", 0) and
                isinstance(notification_id, int) and notification_id >= 0 and
                not isinstance(notification_id, bool) and notification_id > 0 and
                notification_id != 0xFFFFFFFFFFFFFFFF
            )
    if tick_calls:
        parsed.errors.append(
            f"{len(tick_calls)} Tick call(s) had no observed return at end of trace")
    if early_tick_returns:
        parsed.errors.append(
            f"{sum(len(items) for items in early_tick_returns.values())} Tick return(s) "
            "had no observed call at end of trace")
    return parsed


def _parse_lifecycle(paths: list[pathlib.Path], role: str,
                     discovery_errors: Iterable[str] = ()) -> ParsedLifecycle:
    live_path = paths[-1]
    parsed = ParsedLifecycle(role=role, path=live_path)
    parsed.errors.extend(discovery_errors)
    aggregate_digest = hashlib.sha256()
    previous_file_seq: Optional[int] = None
    seen_sequences: set[int] = set()
    sequence_inversions = 0
    sequence_overflow_reported = False
    allowed_kinds = {
        "meta", "call", "return", "callback", "notify", "net",
        "error", "fatal", "crash",
    }

    for path in paths:
        try:
            before, stream = _open_stable(path)
        except FileNotFoundError:
            parsed.errors.append(f"missing emulator lifecycle trace: {path}")
            parsed.stable_during_read = False
            continue
        digest = hashlib.sha256()
        file_bytes = 0
        file_events = 0
        def consume_lifecycle_bytes(chunk: bytes) -> None:
            nonlocal file_bytes
            digest.update(chunk)
            aggregate_digest.update(chunk)
            file_bytes += len(chunk)
            parsed.byte_count += len(chunk)

        with stream:
            for line_number, raw in _bounded_jsonl_records(
                    stream, consume_lifecycle_bytes):
                location = f"{path.name}:{line_number}"
                if raw is None:
                    parsed.errors.append(
                        f"lifecycle JSONL record exceeds {MAX_JSONL_RECORD_BYTES} bytes at "
                        f"{location}")
                    continue
                if not raw.strip():
                    parsed.errors.append(f"blank lifecycle JSONL record at {location}")
                    continue
                if not _json_nesting_ok(raw):
                    parsed.errors.append(
                        f"lifecycle JSONL record exceeds {MAX_JSON_NESTING} nesting levels at "
                        f"{location}")
                    continue
                try:
                    event = _strict_json_loads(raw)
                except (UnicodeError, ValueError, RecursionError) as error:
                    parsed.errors.append(
                        f"malformed lifecycle JSONL at {location}: {error}")
                    continue
                if not isinstance(event, dict):
                    parsed.errors.append(
                        f"lifecycle record at {location} is not an object")
                    continue
                parsed.event_count += 1
                file_events += 1
                if event.get("v") != 1:
                    parsed.errors.append(f"invalid lifecycle schema version at {location}")
                timestamp = event.get("t")
                if (not isinstance(timestamp, int) or isinstance(timestamp, bool) or
                        timestamp <= 0):
                    parsed.errors.append(f"invalid lifecycle timestamp at {location}")
                thread = event.get("tid")
                if not isinstance(thread, str) or not thread or len(thread) > 128:
                    parsed.errors.append(f"invalid lifecycle thread token at {location}")
                kind = event.get("kind")
                if not isinstance(kind, str) or kind not in allowed_kinds:
                    parsed.errors.append(f"invalid lifecycle kind at {location}")
                    kind = None
                function = event.get("fn")
                if function is not None and (
                        not isinstance(function, str) or not FUNCTION_RE.fullmatch(function)):
                    parsed.errors.append(f"invalid lifecycle function at {location}")

                seq = event.get("seq")
                if not isinstance(seq, int) or isinstance(seq, bool) or seq < 0:
                    parsed.errors.append(
                        f"invalid lifecycle sequence at {location}: {seq!r}")
                else:
                    if seq in seen_sequences:
                        parsed.errors.append(
                            f"duplicate lifecycle sequence {seq} at {location}")
                    elif len(seen_sequences) >= MAX_LIFECYCLE_EVENTS:
                        if not sequence_overflow_reported:
                            parsed.errors.append(
                                f"lifecycle event count exceeds {MAX_LIFECYCLE_EVENTS}")
                            sequence_overflow_reported = True
                    else:
                        seen_sequences.add(seq)
                    if previous_file_seq is not None and seq < previous_file_seq:
                        sequence_inversions += 1
                        if sequence_inversions <= 20:
                            parsed.warnings.append(
                                f"lifecycle file-order inversion {previous_file_seq}->{seq}")
                    previous_file_seq = seq
                pid = event.get("pid")
                instance = event.get("inst")
                if (isinstance(pid, int) and not isinstance(pid, bool) and
                        0 < pid <= MAX_WINDOWS_PID):
                    parsed.pids.add(pid)
                else:
                    parsed.errors.append(f"invalid lifecycle pid at {location}")
                if isinstance(instance, str) and instance:
                    parsed.instances.add(instance)
                else:
                    parsed.errors.append(f"invalid lifecycle instance at {location}")
                if kind == "meta" and event.get("event") == "run_start":
                    parsed.run_starts += 1
                if kind == "meta" and event.get("event") == "shutdown":
                    parsed.shutdowns += 1
                if kind == "callback" and function == "EOS_Connect_Login":
                    if _success(event):
                        payload = event.get("payload")
                        if not isinstance(payload, dict):
                            parsed.errors.append(
                                f"Connect login payload is not an object at {location}")
                            parsed.login_failures += 1
                            continue
                        puid = payload.get("puid")
                        if (isinstance(puid, str) and
                                re.fullmatch(r"puid#[0-9a-f]{1,64}", puid)):
                            parsed.login_puids.add(puid)
                        else:
                            parsed.login_failures += 1
                    else:
                        parsed.login_failures += 1
                if function == "EOS_Lobby_LeaveLobby" and kind in {
                        "call", "return", "callback"}:
                    common = {"v", "seq", "t", "pid", "inst", "tid", "kind", "fn", "corr"}
                    expected = set(common)
                    if kind == "call":
                        expected.update({"api", "args"})
                    elif kind == "return":
                        expected.add("void")
                    else:
                        expected.update({"result", "payload"})
                    if set(event) != expected:
                        parsed.errors.append(
                            f"EOS_Lobby_LeaveLobby {kind} has an inexact schema at {location}")
                    corr = event.get("corr")
                    if not isinstance(corr, str) or not re.fullmatch(r"c#[0-9]+", corr):
                        parsed.errors.append(
                            f"EOS_Lobby_LeaveLobby {kind} has an invalid correlation at {location}")
                    if kind == "call" and (
                            not isinstance(event.get("api"), int) or
                            isinstance(event.get("api"), bool) or
                            not isinstance(event.get("args"), dict)):
                        parsed.errors.append(
                            f"EOS_Lobby_LeaveLobby call body is invalid at {location}")
                    if kind == "return" and event.get("void") is not True:
                        parsed.errors.append(
                            f"EOS_Lobby_LeaveLobby return body is invalid at {location}")
                    if kind == "callback" and (
                            not isinstance(event.get("result"), dict) or
                            set(event.get("result", {})) != {"code", "name"} or
                            not isinstance(event.get("payload"), dict)):
                        parsed.errors.append(
                            f"EOS_Lobby_LeaveLobby callback body is invalid at {location}")
                    retained = dict(event)
                    retained["_source"] = location
                    parsed.leave_records.append(retained)
                if kind == "net" and event.get("event") == "lobby_terminal":
                    required = {
                        "v", "seq", "t", "pid", "inst", "tid", "kind", "event",
                        "corr", "lobby", "reason",
                    }
                    if set(event) != required:
                        parsed.errors.append(
                            f"lobby_terminal has an inexact schema at {location}")
                    corr = event.get("corr")
                    lobby = event.get("lobby")
                    reason = event.get("reason")
                    if not isinstance(corr, str) or not re.fullmatch(r"c#[0-9]+", corr):
                        parsed.errors.append(
                            f"lobby_terminal has an invalid correlation at {location}")
                    if not isinstance(lobby, str) or not re.fullmatch(r"lobby#[0-9]+", lobby):
                        parsed.errors.append(
                            f"lobby_terminal has an invalid redacted lobby label at {location}")
                    if reason != "sole_owner_leave":
                        parsed.errors.append(
                            f"lobby_terminal has an invalid reason at {location}")
                    if (set(event) == required and isinstance(corr, str) and
                            re.fullmatch(r"c#[0-9]+", corr) and
                            isinstance(lobby, str) and re.fullmatch(r"lobby#[0-9]+", lobby) and
                            reason == "sole_owner_leave"):
                        retained = dict(event)
                        retained["_source"] = location
                        parsed.lobby_terminals.append(retained)
                if kind in {"error", "fatal", "crash"}:
                    parsed.explicit_error_events.append(event)

        try:
            after = path.stat()
            stable = (
                before.st_size == after.st_size and
                before.st_mtime_ns == after.st_mtime_ns and
                file_bytes == before.st_size)
        except OSError as error:
            stable = False
            parsed.errors.append(f"could not restat lifecycle segment {path}: {error}")
        parsed.stable_during_read = parsed.stable_during_read and stable
        if not stable:
            parsed.errors.append(f"lifecycle segment changed while analyzed: {path.name}")
        parsed.input_files.append({
            "path": str(path),
            "relative_path": f"{role}/run/{path.name}",
            "byte_count": file_bytes,
            "sha256": digest.hexdigest().upper(),
            "event_count": file_events,
            "stable_during_read": stable,
        })

    parsed.sha256 = aggregate_digest.hexdigest().upper()
    if seen_sequences and 0 not in seen_sequences:
        parsed.errors.append("lifecycle sequence zero is missing from retained segments")
    if sequence_inversions > 20:
        parsed.warnings.append(
            f"{sequence_inversions - 20} additional lifecycle file-order inversions omitted")
    terminal_corrs = [event.get("corr") for event in parsed.lobby_terminals]
    duplicate_corrs = sorted({corr for corr in terminal_corrs
                              if terminal_corrs.count(corr) > 1})
    for corr in duplicate_corrs:
        parsed.errors.append(
            f"duplicate lobby_terminal records share lifecycle correlation {corr}")
    leave_corrs = {event.get("corr") for event in parsed.leave_records
                   if event.get("kind") == "call" and isinstance(event.get("corr"), str)}
    for event in parsed.lobby_terminals:
        if event.get("corr") not in leave_corrs:
            parsed.errors.append(
                "lobby_terminal is not bound to an EOS_Lobby_LeaveLobby call at " +
                str(event.get("_source")))
    return parsed


def _lifecycle_event_ref(role: str, event: Optional[dict[str, Any]],
                         observation: str) -> dict[str, Any]:
    result: dict[str, Any] = {"role": role, "observation": observation,
                              "source": "emulator_lifecycle"}
    if event:
        result.update({
            "sequence": event.get("seq"),
            "time_ns": event.get("t"),
            "function": event.get("fn"),
            "kind": event.get("kind"),
            "event": event.get("event"),
            "correlation": event.get("corr"),
            "lobby": event.get("lobby"),
        })
    return result


def _lifecycle_leave_operations(trace: ParsedLifecycle) -> list[dict[str, Any]]:
    calls = sorted(
        (event for event in trace.leave_records if event.get("kind") == "call"),
        key=lambda event: event.get("seq", -1))
    operations: list[dict[str, Any]] = []
    for call in calls:
        corr = call.get("corr")
        returns = [event for event in trace.leave_records
                   if event.get("kind") == "return" and event.get("corr") == corr]
        callbacks = [event for event in trace.leave_records
                     if event.get("kind") == "callback" and event.get("corr") == corr]
        terminals = [event for event in trace.lobby_terminals if event.get("corr") == corr]
        returned = returns[0] if len(returns) == 1 else None
        callback = callbacks[0] if len(callbacks) == 1 else None
        terminal = terminals[0] if len(terminals) == 1 else None
        base_complete = bool(
            isinstance(corr, str) and re.fullmatch(r"c#[0-9]+", corr) and
            returned and callback and _success(callback))
        ordered = bool(
            base_complete and terminal and
            call.get("seq", -1) < terminal.get("seq", -1) <
            returned.get("seq", -1) < callback.get("seq", -1))
        if len(returns) > 1 or len(callbacks) > 1 or len(terminals) > 1:
            status = STATUS_FAILED
            reason = "duplicate lifecycle records share the Leave correlation"
        elif returned and callback and not _success(callback):
            status = STATUS_FAILED
            reason = "the lifecycle Leave callback reports a non-success result"
        elif terminal and not base_complete:
            status = STATUS_FAILED
            reason = "the terminal signal is bound to an incomplete lifecycle Leave operation"
        elif terminal and not ordered:
            status = STATUS_FAILED
            reason = (
                "the terminal signal is not ordered call < terminal < return < callback")
        elif ordered:
            status = STATUS_PASSED
            reason = "one redacted terminal signal is uniquely bound to the successful Leave"
        else:
            status = STATUS_UNPROVEN
            reason = "the successful Leave has no authoritative correlated terminal signal"
        operations.append({
            "call": call, "return": returned, "callback": callback,
            "terminal": terminal, "status": status, "reason": reason,
        })
    return operations


def _bind_owner_leave_terminals(
        proxy_operations: list[dict[str, Any]], lifecycle: ParsedLifecycle
) -> dict[str, dict[str, Any]]:
    ordered_proxy = sorted(
        proxy_operations, key=lambda item: item.get("call", {}).get("order", -1))
    ordered_lifecycle = _lifecycle_leave_operations(lifecycle)
    # The two independently authenticated streams can only be joined by ordinal when they contain
    # the same complete set of host Leave calls. Any count mismatch is ambiguity, never permission
    # to choose a convenient terminal record.
    if len(ordered_proxy) != len(ordered_lifecycle):
        return {}
    binding: dict[str, dict[str, Any]] = {}
    for proxy_operation, lifecycle_operation in zip(ordered_proxy, ordered_lifecycle):
        event_id = proxy_operation.get("call", {}).get("event_id")
        if isinstance(event_id, str):
            binding[event_id] = lifecycle_operation
    return binding


def _async_operations(trace: ParsedProxy, function: str) -> list[dict[str, Any]]:
    records = trace.matching(function)
    calls = [record for record in records if record.get("direction") == "call"]
    operations: list[dict[str, Any]] = []
    for call in calls:
        call_event_id = call.get("event_id")
        correlation = call_event_id
        returns = [record for record in records
                   if record.get("direction") == "return" and
                   record.get("correlation_id") == correlation]
        callbacks = [record for record in records
                     if record.get("direction") == "callback" and
                     record.get("correlation_id") == correlation]
        returned = returns[0] if len(returns) == 1 else None
        callback = callbacks[0] if len(callbacks) == 1 else None
        binding_valid = bool(
            call.get("correlation_id") == call_event_id and
            returned and returned.get("request_order") == call.get("order") and
            callback and callback.get("request_order") == call.get("order")
        )
        ordering = bool(
            binding_valid and
            call.get("order", 0) < returned.get("order", 0) < callback.get("order", 0)
        )
        tick_order = callback.get("tick_order") if callback else None
        boundary_safe = _safe(returned)
        boundary_valid = bool(
            returned and boundary_safe.get("async_dispatch") is True and
            boundary_safe.get("callback_registered") is True and
            boundary_safe.get("forwarded") is True)
        later_tick = bool(
            ordering and callback.get("_tick_proof") and isinstance(tick_order, int) and
            returned.get("order", 0) < tick_order < callback.get("order", 0)
        )
        if len(returns) > 1 or len(callbacks) > 1:
            status = STATUS_FAILED
            reason = "duplicate return or completion records share one correlation ID"
        elif returned and callback and not binding_valid:
            status = STATUS_FAILED
            reason = "return/completion request fields do not bind the initiating call"
        elif returned and callback and not boundary_valid:
            status = STATUS_FAILED
            reason = "async return boundary reports dispatch/registration/forwarding failure"
        elif callback and returned and callback.get("order", 0) < returned.get("order", 0):
            status = STATUS_FAILED
            reason = "completion was observed synchronously before the API return boundary"
        elif callback and not _success(callback):
            status = STATUS_FAILED
            reason = "completion returned an explicit non-success EOS result"
        elif returned and callback and ordering:
            status = STATUS_PASSED
            reason = "one correlated success completion followed the API return boundary"
        else:
            status = STATUS_UNPROVEN
            reason = "the call/return/completion correlation is incomplete"
        operations.append({
            "function": function,
            "call": call,
            "return": returned,
            "callback": callback,
            "status": status,
            "reason": reason,
            "later_tick": later_tick,
            "binding_valid": binding_valid,
            "boundary_valid": boundary_valid,
            "return_count": len(returns),
            "callback_count": len(callbacks),
        })
    return operations


def _lobby_id(operation: Optional[dict[str, Any]]) -> Any:
    if not operation:
        return None
    callback_id = _safe(operation.get("callback")).get("lobby_id")
    call_id = _safe(operation.get("call")).get("lobby_id")
    return callback_id if callback_id is not None else call_id


def _lobby_tokens(operation: Optional[dict[str, Any]]) -> list[Any]:
    if not operation:
        return []
    return [value for value in (
        _safe(operation.get("call")).get("lobby_id"),
        _safe(operation.get("callback")).get("lobby_id"),
    ) if value is not None]


def _lobby_binding_valid(operation: Optional[dict[str, Any]]) -> bool:
    tokens = _lobby_tokens(operation)
    return all(_valid_lobby(token) for token in tokens) and len(set(tokens)) <= 1


def _operation_criterion(identifier: str, role: str,
                         operation: Optional[dict[str, Any]],
                         expected_lobby: Optional[str] = None) -> dict[str, Any]:
    if operation is None:
        return _criterion(identifier, STATUS_UNPROVEN,
                          "no matching asynchronous operation was observed")
    evidence = [
        _event_ref(role, operation.get("call"), "initiating call"),
        _event_ref(role, operation.get("return"), "API return boundary"),
        _event_ref(role, operation.get("callback"), "completion"),
    ]
    if operation["status"] == STATUS_FAILED:
        return _criterion(identifier, STATUS_FAILED, operation["reason"], evidence)
    if operation["status"] != STATUS_PASSED:
        return _criterion(identifier, STATUS_UNPROVEN, operation["reason"], evidence)
    if not _lobby_binding_valid(operation):
        return _criterion(
            identifier, STATUS_FAILED,
            "the initiating call and completion carry invalid or contradictory lobby tokens",
            evidence, observed_lobby_tokens=_lobby_tokens(operation))
    observed_lobby = _lobby_id(operation)
    if expected_lobby is not None and observed_lobby != expected_lobby:
        return _criterion(
            identifier, STATUS_FAILED,
            "the successful completion referenced a different lobby token",
            evidence, expected_lobby=expected_lobby, observed_lobby=observed_lobby)
    if expected_lobby is None and not _valid_lobby(observed_lobby):
        return _criterion(
            identifier, STATUS_UNPROVEN,
            "the successful completion did not expose a valid run-keyed lobby token",
            evidence, observed_lobby=observed_lobby)
    return _criterion(identifier, STATUS_PASSED,
                      "the correlated asynchronous operation completed with EOS_Success",
                      evidence, lobby_id=observed_lobby)


def _records_between(trace: ParsedProxy, *, function: Optional[str] = None,
                     direction: Optional[str] = None, start_order: int = 0,
                     end_order: Optional[int] = None,
                     start_time: Optional[int] = None,
                     end_time: Optional[int] = None) -> list[dict[str, Any]]:
    result = []
    for record in trace.records:
        order = record.get("order", 0)
        timestamp = record.get("time_us")
        if order <= start_order or (end_order is not None and order >= end_order):
            continue
        if start_time is not None and (not isinstance(timestamp, int) or timestamp < start_time):
            continue
        if end_time is not None and (not isinstance(timestamp, int) or timestamp >= end_time):
            continue
        if function is not None and record.get("function") != function:
            continue
        if direction is not None and record.get("direction") != direction:
            continue
        result.append(record)
    return result


def _find_discoveries(trace: ParsedProxy, find_operations: list[dict[str, Any]],
                      lobby_id: str, start_time: int,
                      end_time: Optional[int]) -> list[dict[str, Any]]:
    discoveries: list[dict[str, Any]] = []
    calls = [operation["call"] for operation in find_operations]
    for operation in find_operations:
        callback = operation.get("callback")
        call = operation.get("call")
        if operation.get("status") != STATUS_PASSED or not callback or not call:
            continue
        timestamp = callback.get("time_us")
        if not isinstance(timestamp, int) or timestamp < start_time:
            continue
        if end_time is not None and timestamp >= end_time:
            continue
        search_handle = _safe(call).get("search_handle")
        if not _valid_handle(search_handle):
            continue
        next_orders = [next_call.get("order") for next_call in calls
                       if next_call.get("order", 0) > call.get("order", 0)]
        window_end = min(next_orders) if next_orders else None
        window = _records_between(
            trace, start_order=callback.get("order", 0), end_order=window_end)
        counts = [record for record in window
                  if record.get("function") == "EOS_LobbySearch_GetSearchResultCount" and
                  record.get("direction") == "return" and
                  _safe(record).get("search_handle") == search_handle and
                  isinstance(_safe(record).get("count"), int)]
        copies = [record for record in window
                  if record.get("function") == "EOS_LobbySearch_CopySearchResultByIndex" and
                  record.get("direction") == "return" and _success(record) and
                  _safe(record).get("search_handle") == search_handle]
        for copied in copies:
            copied_safe = _safe(copied)
            details_handle = copied_safe.get("details_handle")
            search_index = copied_safe.get("search_index")
            infos = [record for record in window
                     if record.get("function") == "EOS_LobbyDetails_CopyInfo" and
                     record.get("direction") == "return" and _success(record) and
                     record.get("order", 0) > copied.get("order", 0) and
                     _safe(record).get("search_handle") == search_handle and
                     _safe(record).get("search_index") == search_index and
                     _safe(record).get("details_handle") == details_handle and
                     _safe(record).get("lobby_id") == lobby_id]
            positive_counts = [
                record for record in counts
                if isinstance(_safe(record).get("count"), int) and
                not isinstance(_safe(record).get("count"), bool) and
                _safe(record).get("count") > 0 and
                record.get("order", 0) < copied.get("order", 0) and
                isinstance(search_index, int) and not isinstance(search_index, bool) and
                0 <= search_index < _safe(record).get("count")
            ]
            if (infos and positive_counts and _valid_handle(details_handle) and
                    isinstance(search_index, int) and not isinstance(search_index, bool) and
                    search_index >= 0):
                discoveries.append({
                    "operation": operation,
                    "search_handle": search_handle,
                    "count": positive_counts[-1],
                    "copy": copied,
                    "info": infos[0],
                    "details_handle": details_handle,
                    "window_end": window_end,
                })
    discoveries.sort(key=lambda item: (
        item["info"].get("time_us", 0), item["info"].get("order", 0),
        item["copy"].get("order", 0)))
    return discoveries


def _public_attributes(trace: ParsedProxy, lobby_id: str,
                       *, details_handle: Optional[str] = None,
                       start_order: Optional[int] = None,
                       end_order: Optional[int] = None,
                       start_time: Optional[int] = None,
                       end_time: Optional[int] = None) -> dict[str, dict[str, Any]]:
    latest: dict[str, tuple[int, dict[str, Any]]] = {}
    for record in trace.records:
        if record.get("function") not in ATTRIBUTE_FUNCTIONS or \
                record.get("direction") != "return" or not _success(record):
            continue
        safe = _safe(record)
        if safe.get("lobby_id") != lobby_id:
            continue
        if details_handle is not None and safe.get("details_handle") != details_handle:
            continue
        timestamp = record.get("time_us")
        order = record.get("order", 0)
        if start_order is not None and order <= start_order:
            continue
        if end_order is not None and order >= end_order:
            continue
        if start_time is not None and (not isinstance(timestamp, int) or timestamp < start_time):
            continue
        if end_time is not None and (not isinstance(timestamp, int) or timestamp >= end_time):
            continue
        attribute = safe.get("attribute")
        visibility = safe.get("visibility")
        if (not isinstance(attribute, dict) or not isinstance(visibility, int) or
                isinstance(visibility, bool) or visibility != 0):
            continue
        key = attribute.get("key")
        value_hmac = attribute.get("value_hmac")
        attribute_type = attribute.get("value_type")
        if (not isinstance(key, str) or not key or
                not isinstance(value_hmac, str) or
                not ATTRIBUTE_HMAC_RE.fullmatch(value_hmac) or
                not isinstance(attribute_type, int) or isinstance(attribute_type, bool) or
                attribute_type not in {0, 1, 2, 3}):
            continue
        latest[key] = (order, {
            "key": key,
            "type": attribute_type,
            "value_hmac": value_hmac,
            "visibility": 0,
            "event_id": record.get("event_id"),
        })
    return {key: value for key, (_, value) in latest.items()}


def _attribute_projection(attributes: dict[str, dict[str, Any]]) -> dict[str, tuple[Any, Any]]:
    return {key: (value.get("type"), value.get("value_hmac"))
            for key, value in attributes.items()}


def _attribute_from_index_return(record: dict[str, Any]) -> Optional[dict[str, Any]]:
    if (record.get("function") != "EOS_LobbyDetails_CopyAttributeByIndex" or
            record.get("direction") != "return" or not _success(record)):
        return None
    safe = _safe(record)
    attribute = safe.get("attribute")
    visibility = safe.get("visibility")
    if (not isinstance(attribute, dict) or not isinstance(visibility, int) or
            isinstance(visibility, bool) or visibility not in {0, 1}):
        return None
    key = attribute.get("key")
    value_hmac = attribute.get("value_hmac")
    attribute_type = attribute.get("value_type")
    if (not isinstance(key, str) or not key or
            not isinstance(value_hmac, str) or
            not ATTRIBUTE_HMAC_RE.fullmatch(value_hmac) or
            not isinstance(attribute_type, int) or isinstance(attribute_type, bool) or
            attribute_type not in {0, 1, 2, 3}):
        return None
    return {
        "key": key,
        "type": attribute_type,
        "value_hmac": value_hmac,
        "visibility": visibility,
        "event_id": record.get("event_id"),
    }


def _attribute_signature(attribute: dict[str, Any]) -> tuple[Any, Any, Any, Any]:
    return (
        attribute.get("key"), attribute.get("type"),
        attribute.get("value_hmac"), attribute.get("visibility"))


def _complete_attribute_enumerations(
        trace: ParsedProxy, lobby_id: str, details_handle: str, *,
        search_handle: Optional[str] = None, search_index: Optional[int] = None,
        start_order: int = 0, end_order: Optional[int] = None,
        start_time: Optional[int] = None,
        end_time: Optional[int] = None) -> list[dict[str, Any]]:
    """Return coherent count + exact indexed enumerations for one details handle."""
    def in_window(record: dict[str, Any]) -> bool:
        order = record.get("order", 0)
        timestamp = record.get("time_us")
        if order <= start_order or (end_order is not None and order >= end_order):
            return False
        if start_time is not None and (
                not isinstance(timestamp, int) or timestamp < start_time):
            return False
        if end_time is not None and (
                not isinstance(timestamp, int) or timestamp >= end_time):
            return False
        safe = _safe(record)
        if safe.get("details_handle") != details_handle or safe.get("lobby_id") != lobby_id:
            return False
        if search_handle is not None and (
                safe.get("search_handle") != search_handle or
                safe.get("search_index") != search_index):
            return False
        return True

    records = [record for record in trace.records if in_window(record)]
    counts = [record for record in records
              if record.get("function") == "EOS_LobbyDetails_GetAttributeCount" and
              record.get("direction") == "return" and
              isinstance(_safe(record).get("count"), int) and
              not isinstance(_safe(record).get("count"), bool) and
              _safe(record).get("count") > 0]
    infos = [record for record in trace.records
             if record.get("function") == "EOS_LobbyDetails_CopyInfo" and
             record.get("direction") == "return" and _success(record) and
             _safe(record).get("details_handle") == details_handle and
             _safe(record).get("lobby_id") == lobby_id and
             record.get("order", 0) >= start_order and
             (end_order is None or record.get("order", 0) < end_order) and
             (start_time is None or (
                 isinstance(record.get("time_us"), int) and
                 record.get("time_us") >= start_time)) and
             (end_time is None or (
                 isinstance(record.get("time_us"), int) and
                 record.get("time_us") < end_time)) and
             (search_handle is None or (
                 _safe(record).get("search_handle") == search_handle and
                 _safe(record).get("search_index") == search_index))]
    results: list[dict[str, Any]] = []
    for position, count_record in enumerate(counts):
        count = _safe(count_record)["count"]
        count_order = count_record.get("order", 0)
        next_count_order = (
            counts[position + 1].get("order", 0) if position + 1 < len(counts)
            else end_order)
        indexed = [record for record in records
                   if record.get("function") == "EOS_LobbyDetails_CopyAttributeByIndex" and
                   record.get("direction") == "return" and _success(record) and
                   record.get("order", 0) > count_order and
                   (next_count_order is None or record.get("order", 0) < next_count_order)]
        by_index: dict[int, tuple[dict[str, Any], dict[str, Any]]] = {}
        valid = True
        for record in indexed:
            index = _safe(record).get("index")
            attribute = _attribute_from_index_return(record)
            if (not isinstance(index, int) or isinstance(index, bool) or
                    attribute is None):
                valid = False
                break
            existing = by_index.get(index)
            if existing and _attribute_signature(existing[0]) != \
                    _attribute_signature(attribute):
                valid = False
                break
            by_index[index] = (attribute, record)
            if set(by_index) == set(range(count)):
                # One exact enumeration is complete.  Later frame polls belong
                # to a subsequent observation even when trace compaction has
                # removed their duplicate GetAttributeCount return.
                break
        if not valid or set(by_index) != set(range(count)):
            continue
        attributes = [by_index[index][0] for index in range(count)]
        if len({attribute["key"] for attribute in attributes}) != count:
            continue
        preceding_infos = [record for record in infos
                           if record.get("order", 0) < count_order]
        if not preceding_infos:
            continue
        info = max(preceding_infos, key=lambda record: record.get("order", 0))
        public = {attribute["key"]: attribute for attribute in attributes
                  if attribute["visibility"] == 0}
        results.append({
            "details_handle": details_handle,
            "count": count,
            "count_record": count_record,
            "info": info,
            "records": [count_record] +
                       [by_index[index][1] for index in range(count)],
            "attributes": public,
            "projection": _attribute_projection(public),
            "first_order": count_order,
            "last_order": max(by_index[index][1].get("order", 0)
                              for index in range(count)),
        })
    return results


def _successful_update_callbacks(trace: ParsedProxy, lobby_id: str,
                                 start_time: int,
                                 end_time: Optional[int]) -> list[dict[str, Any]]:
    callbacks = [record for record in trace.records
                 if record.get("function") == "EOS_Lobby_UpdateLobby" and
                 record.get("direction") == "callback" and _success(record) and
                 _safe(record).get("lobby_id") == lobby_id and
                 isinstance(record.get("time_us"), int) and
                 record.get("time_us") >= start_time and
                 (end_time is None or record.get("time_us") < end_time)]
    callbacks.sort(key=lambda record: (record.get("time_us", 0), record.get("order", 0)))
    return callbacks


def _revision_boundary(callbacks: list[dict[str, Any]], timestamp: Any) -> int:
    if not isinstance(timestamp, int):
        return -1
    return sum(1 for record in callbacks if record.get("time_us", 0) <= timestamp)


def _roster_snapshots(trace: ParsedProxy, lobby_id: str,
                      *, start_time: Optional[int] = None,
                      end_time: Optional[int] = None) -> list[dict[str, Any]]:
    counts = [record for record in trace.records
              if record.get("function") == "EOS_LobbyDetails_GetMemberCount" and
              record.get("direction") == "return" and
              _safe(record).get("lobby_id") == lobby_id]
    members = [record for record in trace.records
               if record.get("function") == "EOS_LobbyDetails_GetMemberByIndex" and
               record.get("direction") == "return" and
               _safe(record).get("lobby_id") == lobby_id]
    snapshots: list[dict[str, Any]] = []
    for count_record in counts:
        timestamp = count_record.get("time_us")
        if start_time is not None and (not isinstance(timestamp, int) or timestamp < start_time):
            continue
        if end_time is not None and (not isinstance(timestamp, int) or timestamp >= end_time):
            continue
        safe = _safe(count_record)
        details_handle = safe.get("details_handle")
        count = safe.get("count")
        if (not _valid_handle(details_handle) or not isinstance(count, int) or
                isinstance(count, bool) or count < 0):
            continue
        later_counts = [record.get("order") for record in counts
                        if _safe(record).get("details_handle") == details_handle and
                        record.get("order", 0) > count_record.get("order", 0)]
        bound = min(later_counts) if later_counts else None
        selected = [record for record in members
                    if _safe(record).get("details_handle") == details_handle and
                    record.get("order", 0) > count_record.get("order", 0) and
                    (bound is None or record.get("order", 0) < bound) and
                    isinstance(record.get("time_us"), int) and
                    record.get("time_us") >= timestamp and
                    (end_time is None or record.get("time_us") < end_time)]
        by_index: dict[int, str] = {}
        evidence = [count_record]
        duplicate_index = False
        for member in selected:
            index = _safe(member).get("index")
            user = _safe(member).get("member_user")
            if (not isinstance(index, int) or isinstance(index, bool) or index < 0 or
                    not _valid_puid(user)):
                continue
            if index in by_index and by_index[index] != user:
                duplicate_index = True
            by_index[index] = user
            evidence.append(member)
        complete = (
            not duplicate_index and set(by_index) == set(range(count)) and
            len(set(by_index.values())) == count
        )
        snapshots.append({
            "count": count,
            "members": [by_index[index] for index in sorted(by_index)],
            "member_set": set(by_index.values()),
            "complete": complete,
            "time_us": timestamp,
            "order": count_record.get("order"),
            "details_handle": details_handle,
            "records": evidence,
        })
    return snapshots


def _notifications(trace: ParsedProxy, lobby_id: str,
                   *, start_time: Optional[int] = None,
                   end_time: Optional[int] = None) -> list[dict[str, Any]]:
    result = []
    for record in trace.records:
        if record.get("direction") != "notification" or \
                record.get("function") not in NOTIFICATION_FUNCTIONS:
            continue
        if _safe(record).get("lobby_id") != lobby_id:
            continue
        timestamp = record.get("time_us")
        if start_time is not None and (not isinstance(timestamp, int) or timestamp < start_time):
            continue
        if end_time is not None and (not isinstance(timestamp, int) or timestamp >= end_time):
            continue
        result.append(record)
    return result


def _membership_notifications(
        records: list[dict[str, Any]], client_puid: Optional[str],
        expected_member_status: int) -> list[dict[str, Any]]:
    """Return records that actually signal membership for this phase.

    RoR2 commonly consumes the generic LobbyUpdate notification, which is a
    valid state-change signal.  MemberStatus is stronger and must name the
    client plus JOINED/LEFT as appropriate.  MemberUpdate describes member
    attributes and is never treated as a join/leave signal by itself.
    """
    result = []
    for record in records:
        function = record.get("function")
        if function == "EOS_Lobby_AddNotifyLobbyUpdateReceived":
            result.append(record)
        elif function == "EOS_Lobby_AddNotifyLobbyMemberStatusReceived":
            safe = _safe(record)
            if (client_puid is not None and safe.get("target_user") == client_puid and
                    isinstance(safe.get("member_status"), int) and
                    not isinstance(safe.get("member_status"), bool) and
                    safe.get("member_status") == expected_member_status):
                result.append(record)
    return result


def _first_matching_operation(operations: list[dict[str, Any]], lobby_id: str,
                              *, start_time: Optional[int] = None,
                              end_time: Optional[int] = None,
                              start_order: Optional[int] = None) -> Optional[dict[str, Any]]:
    for operation in operations:
        call = operation.get("call")
        timestamp = call.get("time_us") if call else None
        if lobby_id not in _lobby_tokens(operation):
            continue
        if start_order is not None and call.get("order", 0) <= start_order:
            continue
        if start_time is not None and (not isinstance(timestamp, int) or timestamp < start_time):
            continue
        if end_time is not None and (not isinstance(timestamp, int) or timestamp >= end_time):
            continue
        return operation
    return None


def _callback_criterion(operations: list[tuple[str, Optional[dict[str, Any]]]]) -> dict[str, Any]:
    evidence: list[dict[str, Any]] = []
    missing: list[str] = []
    violations: list[str] = []
    for label, operation in operations:
        if not operation:
            missing.append(label)
            continue
        callback = operation.get("callback")
        returned = operation.get("return")
        evidence.extend([
            _event_ref(label, returned, "API return boundary"),
            _event_ref(label, callback, "completion delivered from Tick"),
        ])
        if operation.get("status") == STATUS_FAILED:
            violations.append(f"{label}: {operation.get('reason')}")
        elif operation.get("status") != STATUS_PASSED or not operation.get("later_tick"):
            missing.append(label)
    if violations:
        return _criterion(
            "callbacks_deferred_to_later_tick", STATUS_FAILED,
            "at least one completion contradicted the asynchronous return boundary: " +
            "; ".join(violations), evidence)
    if missing:
        return _criterion(
            "callbacks_deferred_to_later_tick", STATUS_UNPROVEN,
            "later-Tick proof is missing for: " + ", ".join(missing), evidence)
    return _criterion(
        "callbacks_deferred_to_later_tick", STATUS_PASSED,
        "each required completion followed its API return and was enclosed by a later Tick",
        evidence)


def _build_cycle(index: int, create_operation: dict[str, Any],
                 next_create_time: Optional[int], host: ParsedProxy,
                 client: ParsedProxy, host_puid: Optional[str],
                 client_puid: Optional[str], operations: dict[str, list[dict[str, Any]]],
                 owner_leave_terminals: dict[str, dict[str, Any]]) -> dict[str, Any]:
    create_call = create_operation.get("call") or {}
    create_callback = create_operation.get("callback") or {}
    start_time = create_call.get("time_us")
    if not isinstance(start_time, int):
        start_time = 0
    lobby_id = _lobby_id(create_operation)
    criteria: list[dict[str, Any]] = []

    create_criterion = _operation_criterion(
        "host_create_success", "host", create_operation)
    criteria.append(create_criterion)

    discoveries: list[dict[str, Any]] = []
    host_updates: list[dict[str, Any]] = []
    join_candidates = list(operations["client_join"] + operations["client_join_by_id"])
    join_candidates.sort(key=lambda item: (
        item.get("call", {}).get("time_us", 0),
        item.get("call", {}).get("order", 0)))
    if _valid_lobby(lobby_id):
        host_updates = _successful_update_callbacks(
            host, lobby_id, start_time, next_create_time)
        discoveries = _find_discoveries(
            client, operations["client_find"], lobby_id, start_time, next_create_time)
        for candidate in discoveries:
            info = candidate["info"]
            join = _first_matching_operation(
                join_candidates, lobby_id,
                start_time=info.get("time_us"), end_time=next_create_time,
                start_order=info.get("order"))
            candidate["join_operation"] = join
            bounds = [value for value in (
                candidate.get("window_end"),
                join.get("call", {}).get("order") if join else None)
                      if isinstance(value, int)]
            candidate_end_order = min(bounds) if bounds else None
            candidate["end_order"] = candidate_end_order
            candidate_revision = _revision_boundary(
                host_updates, info.get("time_us"))
            candidate["revision_boundary"] = candidate_revision
            enumerations = _complete_attribute_enumerations(
                client, lobby_id, candidate["details_handle"],
                search_handle=candidate["search_handle"],
                search_index=_safe(candidate["copy"]).get("search_index"),
                start_order=info.get("order", 0), end_order=candidate_end_order,
                start_time=info.get("time_us"),
                end_time=None if join else next_create_time)
            compatible_enumerations = []
            for enumeration in enumerations:
                timestamps = [
                    enumeration["info"].get("time_us"),
                    *[record.get("time_us") for record in enumeration["records"]],
                ]
                revisions = {
                    _revision_boundary(host_updates, timestamp)
                    for timestamp in timestamps if isinstance(timestamp, int)
                }
                if revisions == {candidate_revision}:
                    enumeration["revision_boundary"] = candidate_revision
                    compatible_enumerations.append(enumeration)
            projections = {
                tuple(sorted(enumeration["projection"].items()))
                for enumeration in compatible_enumerations
            }
            candidate["enumeration_conflict"] = len(projections) > 1
            candidate["complete_enumeration"] = (
                max(compatible_enumerations, key=lambda item: (
                    item["count"], item["last_order"]))
                if compatible_enumerations else None)
            candidate["partial_attributes"] = _public_attributes(
                client, lobby_id, details_handle=candidate["details_handle"],
                start_order=info.get("order", 0), end_order=candidate_end_order,
                start_time=info.get("time_us"),
                end_time=None if join else next_create_time)

    joined_discoveries = [candidate for candidate in discoveries
                          if candidate.get("join_operation")]
    selectable_discoveries = joined_discoveries or discoveries

    def discovery_strength(candidate: dict[str, Any]) -> tuple[Any, ...]:
        enumeration = candidate.get("complete_enumeration")
        proof_rank = 0
        if enumeration:
            proof_rank = 1 if candidate.get("enumeration_conflict") else 2
        return (
            proof_rank,
            enumeration.get("count", 0) if enumeration else
            len(candidate.get("partial_attributes", {})),
            candidate["info"].get("time_us", 0),
            candidate["info"].get("order", 0),
            enumeration.get("last_order", 0) if enumeration else 0,
        )

    discovery: Optional[dict[str, Any]] = (
        max(selectable_discoveries, key=discovery_strength)
        if selectable_discoveries else None)
    complete_candidates_by_revision: dict[int, set[tuple[Any, ...]]] = {}
    for candidate in joined_discoveries:
        enumeration = candidate.get("complete_enumeration")
        revision = candidate.get("revision_boundary")
        if enumeration and isinstance(revision, int):
            complete_candidates_by_revision.setdefault(revision, set()).add(
                tuple(sorted(enumeration["projection"].items())))
    conflicting_candidate_revisions = sorted(
        revision for revision, projections in complete_candidates_by_revision.items()
        if len(projections) > 1)
    cross_candidate_enumeration_conflict = bool(conflicting_candidate_revisions)
    if discovery:
        selected_enumeration = discovery.get("complete_enumeration")
        discovery_evidence = [
            _event_ref("client", discovery["operation"].get("call"), "Find call"),
            _event_ref("client", discovery["operation"].get("callback"), "Find success"),
            _event_ref("client", discovery["count"], "positive search result count"),
            _event_ref("client", discovery["copy"], "copied search result"),
            _event_ref("client", discovery["info"], "copied lobby info"),
        ]
        if selected_enumeration:
            discovery_evidence.append(_event_ref(
                "client", selected_enumeration["count_record"],
                "complete attribute enumeration count"))
        criteria.append(_criterion(
            "client_find_discovery", STATUS_PASSED,
            "a successful Find produced a positive result count and copied this host lobby; "
            "the strongest latest pre-Join candidate was selected",
            discovery_evidence, search_handle=discovery["search_handle"],
            lobby_id=lobby_id, candidate_count=len(discoveries),
            pre_join_candidate_count=len(joined_discoveries),
            selected_discovery_complete=bool(selected_enumeration),
            selected_details_handle=discovery["details_handle"],
            conflicting_complete_candidate_revisions=
            conflicting_candidate_revisions))
    else:
        criteria.append(_criterion(
            "client_find_discovery", STATUS_UNPROVEN,
            "no successful Find/result-count/result-copy/details chain exposed the host lobby"))

    join_operation = discovery.get("join_operation") if discovery else None

    details_criterion: dict[str, Any]
    if not discovery:
        details_criterion = _criterion(
            "discovered_lobby_details_match", STATUS_UNPROVEN,
            "the discovered details handle was not established")
    else:
        client_info = discovery["info"]
        client_safe = _safe(client_info)
        client_info_time = client_info.get("time_us")
        create_safe = _safe(create_call)
        update_callbacks = [
            record for record in host_updates
            if isinstance(client_info_time, int) and
            record.get("time_us") <= client_info_time]
        create_completion_time = create_callback.get("time_us")
        if not isinstance(create_completion_time, int):
            create_completion_time = start_time
        snapshot_floor = max(
            [start_time, create_completion_time] +
            [record["time_us"] for record in update_callbacks])
        host_infos = [record for record in host.records
                      if record.get("function") == "EOS_LobbyDetails_CopyInfo" and
                      record.get("direction") == "return" and _success(record) and
                      _safe(record).get("lobby_id") == lobby_id and
                      isinstance(record.get("time_us"), int) and
                      record.get("time_us") >= snapshot_floor and
                      isinstance(client_info_time, int) and
                      record.get("time_us") <= client_info_time and
                      (next_create_time is None or record.get("time_us") < next_create_time)]
        host_info = max(
            host_infos, key=lambda record: (record.get("time_us", 0), record.get("order", 0))
        ) if host_infos else None
        host_safe = _safe(host_info)
        expected_max = (
            host_safe.get("max_members") if host_info else create_safe.get("max_members"))
        scalar_mismatches: list[str] = []
        if client_safe.get("lobby_id") != lobby_id:
            scalar_mismatches.append("lobby_id")
        if host_puid is None or client_safe.get("owner_user") != host_puid:
            scalar_mismatches.append("owner_user")
        if (not isinstance(expected_max, int) or isinstance(expected_max, bool) or
                expected_max < 2 or client_safe.get("max_members") != expected_max):
            scalar_mismatches.append("max_members")
        permission = client_safe.get("permission")
        if (not isinstance(permission, int) or isinstance(permission, bool) or
                permission not in {0, 1, 2}):
            scalar_mismatches.append("permission")
        if not isinstance(client_safe.get("allow_invites"), bool):
            scalar_mismatches.append("allow_invites")
        if host_info:
            for key in (
                    "owner_user", "permission", "max_members", "available_slots",
                    "allow_invites"):
                if host_safe.get(key) != client_safe.get(key):
                    scalar_mismatches.append(key)
            if not update_callbacks:
                for key in ("permission", "max_members", "allow_invites"):
                    if key in create_safe and host_safe.get(key) != create_safe.get(key):
                        scalar_mismatches.append(key)
        available_slots = client_safe.get("available_slots")
        if (not isinstance(available_slots, int) or isinstance(available_slots, bool) or
                not isinstance(expected_max, int) or
                isinstance(expected_max, bool) or
                expected_max < 1 or available_slots != expected_max - 1):
            scalar_mismatches.append("available_slots")
        client_enumeration = discovery.get("complete_enumeration")
        observed_attributes = (
            client_enumeration["attributes"] if client_enumeration
            else discovery.get("partial_attributes", {}))
        observed_projection = _attribute_projection(observed_attributes)
        client_revision = discovery.get("revision_boundary")

        host_snapshots: list[dict[str, Any]] = []
        host_handles = sorted({
            _safe(record).get("details_handle")
            for record in host.records
            if record.get("function") == "EOS_LobbyDetails_CopyInfo" and
            record.get("direction") == "return" and _success(record) and
            _safe(record).get("lobby_id") == lobby_id and
            _valid_handle(_safe(record).get("details_handle")) and
            isinstance(record.get("time_us"), int) and
            record.get("time_us") >= start_time and
            (next_create_time is None or record.get("time_us") < next_create_time)
        })
        for details_handle in host_handles:
            for snapshot in _complete_attribute_enumerations(
                    host, lobby_id, details_handle, start_time=start_time,
                    end_time=next_create_time):
                # CopyInfo establishes that this retained handle belongs to the
                # lobby.  The coherent attribute observation itself begins at
                # GetAttributeCount: semantic trace compaction can discard
                # identical intermediate CopyInfo polls while preserving a
                # later count/index enumeration across an Update callback.
                snapshot_records = snapshot["records"]
                revisions = {
                    _revision_boundary(host_updates, record.get("time_us"))
                    for record in snapshot_records
                    if isinstance(record.get("time_us"), int)
                }
                if len(revisions) == 1:
                    snapshot["revision_boundary"] = next(iter(revisions))
                    host_snapshots.append(snapshot)
        compatible_host_snapshots = [
            snapshot for snapshot in host_snapshots
            if snapshot.get("revision_boundary") == client_revision]
        host_projection_variants = {
            tuple(sorted(snapshot["projection"].items()))
            for snapshot in compatible_host_snapshots
        }
        host_snapshot_conflict = len(host_projection_variants) > 1
        exact_host_snapshots = [
            snapshot for snapshot in compatible_host_snapshots
            if snapshot["projection"] == observed_projection]
        client_time = client_info.get("time_us", 0)

        def host_snapshot_distance(snapshot: dict[str, Any]) -> tuple[Any, ...]:
            timestamp = snapshot["count_record"].get("time_us", 0)
            distance = abs(timestamp - client_time) if (
                isinstance(timestamp, int) and isinstance(client_time, int)) else sys.maxsize
            return (distance, -snapshot["last_order"])

        host_snapshot = None
        if exact_host_snapshots:
            host_snapshot = min(exact_host_snapshots, key=host_snapshot_distance)
        elif compatible_host_snapshots:
            host_snapshot = min(compatible_host_snapshots, key=host_snapshot_distance)
        expected_projection = (
            host_snapshot["projection"] if host_snapshot else {})
        mismatched_attributes = sorted(
            key for key in set(expected_projection) & set(observed_projection)
            if expected_projection[key] != observed_projection[key])
        missing_attributes = sorted(
            key for key in expected_projection if key not in observed_projection)
        unexpected_attributes = sorted(
            key for key in observed_projection if key not in expected_projection)
        evidence = [
            _event_ref("host", create_call, "host lobby create request"),
            _event_ref("client", client_info, "discovered lobby info"),
        ]
        if host_info:
            evidence.append(_event_ref("host", host_info, "host lobby info"))
        if client_enumeration:
            evidence.extend(
                _event_ref("client", record, "complete discovered attribute enumeration")
                for record in client_enumeration["records"])
        if host_snapshot:
            evidence.extend(
                _event_ref("host", record, "coherent host attribute enumeration")
                for record in host_snapshot["records"])

        complete_projection_mismatch = bool(
            client_enumeration and host_snapshot and
            expected_projection != observed_projection)
        partial_projection_contradiction = bool(
            not client_enumeration and host_snapshot and
            (mismatched_attributes or unexpected_attributes))
        if (scalar_mismatches or discovery.get("enumeration_conflict") or
                cross_candidate_enumeration_conflict or
                host_snapshot_conflict or complete_projection_mismatch or
                partial_projection_contradiction):
            details_criterion = _criterion(
                "discovered_lobby_details_match", STATUS_FAILED,
                "discovered details or a complete enumeration contradict coherent "
                "host/create evidence",
                evidence, scalar_mismatches=sorted(set(scalar_mismatches)),
                missing_public_attributes=missing_attributes,
                mismatched_public_attributes=mismatched_attributes,
                unexpected_public_attributes=unexpected_attributes,
                client_enumeration_conflict=bool(
                    discovery.get("enumeration_conflict")),
                cross_candidate_enumeration_conflict=
                cross_candidate_enumeration_conflict,
                conflicting_complete_candidate_revisions=
                conflicting_candidate_revisions,
                host_snapshot_conflict=host_snapshot_conflict,
                expected_attribute_keys=sorted(expected_projection),
                observed_attribute_keys=sorted(observed_projection))
        elif (not host_snapshot or not expected_projection or
              not client_enumeration or missing_attributes):
            details_criterion = _criterion(
                "discovered_lobby_details_match", STATUS_UNPROVEN,
                "ID/owner/capacity are visible, but temporally compatible complete host and "
                "client public-attribute enumerations were not both observed",
                evidence, expected_attribute_keys=sorted(expected_projection),
                observed_attribute_keys=sorted(observed_projection),
                missing_public_attributes=missing_attributes,
                client_enumeration_complete=bool(client_enumeration),
                compatible_host_snapshot_count=len(compatible_host_snapshots),
                revision_boundary=client_revision)
        else:
            details_criterion = _criterion(
                "discovered_lobby_details_match", STATUS_PASSED,
                "the discovered ID, owner, capacity, settings, and exact complete public "
                "attribute enumeration match the host create evidence and one coherent host "
                "revision",
                evidence, expected_attribute_keys=sorted(expected_projection),
                observed_attribute_keys=sorted(observed_projection),
                attribute_count=client_enumeration["count"],
                revision_boundary=client_revision)
    criteria.append(details_criterion)

    join_criterion = _operation_criterion(
        "client_join_success", "client", join_operation,
        lobby_id if _valid_lobby(lobby_id) else None)
    criteria.append(join_criterion)

    join_call_time = (
        join_operation.get("call", {}).get("time_us") if join_operation else None)
    join_callback_time = (
        join_operation.get("callback", {}).get("time_us") if join_operation else None)
    client_leave_operation = None
    host_two: Optional[dict[str, Any]] = None
    client_two: Optional[dict[str, Any]] = None
    if _valid_lobby(lobby_id) and isinstance(join_call_time, int):
        client_leaves = operations["client_leave"]
        client_leave_operation = _first_matching_operation(
            client_leaves, lobby_id,
            start_time=join_callback_time if isinstance(join_callback_time, int) else join_call_time,
            end_time=next_create_time)
        leave_call_time = (
            client_leave_operation.get("call", {}).get("time_us")
            if client_leave_operation else next_create_time)
        host_snapshots = _roster_snapshots(
            host, lobby_id, start_time=join_call_time, end_time=leave_call_time)
        client_snapshots = _roster_snapshots(
            client, lobby_id,
            start_time=join_callback_time if isinstance(join_callback_time, int) else join_call_time,
            end_time=leave_call_time)
        host_two = next((snapshot for snapshot in host_snapshots
                         if snapshot["complete"] and snapshot["count"] == 2), None)
        client_two = next((snapshot for snapshot in client_snapshots
                           if snapshot["complete"] and snapshot["count"] == 2), None)

    expected_roster = (
        {host_puid, client_puid} if host_puid and client_puid else set())
    roster_evidence: list[dict[str, Any]] = []
    if host_two:
        roster_evidence.extend(_event_ref("host", record, "host roster enumeration")
                               for record in host_two["records"])
    if client_two:
        roster_evidence.extend(_event_ref("client", record, "client roster enumeration")
                               for record in client_two["records"])
    if host_two and client_two and host_two["member_set"] == client_two["member_set"] == expected_roster:
        roster_criterion = _criterion(
            "identical_two_member_rosters", STATUS_PASSED,
            "both details handles enumerated exactly the same host and client PUID tokens",
            roster_evidence, members=sorted(expected_roster))
    elif host_two and client_two:
        roster_criterion = _criterion(
            "identical_two_member_rosters", STATUS_FAILED,
            "the two explicit two-member enumerations disagree or do not contain both role PUIDs",
            roster_evidence, host_members=sorted(host_two["member_set"]),
            client_members=sorted(client_two["member_set"]),
            expected_members=sorted(expected_roster))
    else:
        roster_criterion = _criterion(
            "identical_two_member_rosters", STATUS_UNPROVEN,
            "a complete, post-join two-member enumeration was not observed on both roles",
            roster_evidence)
    criteria.append(roster_criterion)

    leave_call_time = (
        client_leave_operation.get("call", {}).get("time_us")
        if client_leave_operation else None)
    host_join_notifications = []
    client_join_notifications = []
    if _valid_lobby(lobby_id) and isinstance(join_call_time, int):
        host_join_notifications = _notifications(
            host, lobby_id, start_time=join_call_time,
            end_time=leave_call_time)
        client_join_notifications = _notifications(
            client, lobby_id, start_time=join_call_time,
            end_time=leave_call_time)

    leave_criterion = _operation_criterion(
        "client_leave_success", "client", client_leave_operation,
        lobby_id if _valid_lobby(lobby_id) else None)

    host_one: Optional[dict[str, Any]] = None
    host_leave_notifications: list[dict[str, Any]] = []
    leave_callback_time = (
        client_leave_operation.get("callback", {}).get("time_us")
        if client_leave_operation else None)
    terminal_start = (
        leave_callback_time if isinstance(leave_callback_time, int)
        else leave_call_time if isinstance(leave_call_time, int) else start_time)
    destroy_operation = None
    owner_leave_operation = None
    if _valid_lobby(lobby_id):
        destroy_operation = _first_matching_operation(
            operations["host_destroy"], lobby_id,
            start_time=terminal_start, end_time=next_create_time)
        if destroy_operation is None:
            owner_leave_operation = _first_matching_operation(
                operations["host_leave"], lobby_id,
                start_time=terminal_start, end_time=next_create_time)
    terminal_operation = destroy_operation or owner_leave_operation
    terminal_call_time = (
        terminal_operation.get("call", {}).get("time_us")
        if terminal_operation else next_create_time)
    if _valid_lobby(lobby_id) and isinstance(leave_call_time, int):
        host_after_leave = _roster_snapshots(
            host, lobby_id, start_time=leave_call_time, end_time=next_create_time)
        host_one = next((snapshot for snapshot in host_after_leave
                         if snapshot["complete"] and snapshot["count"] == 1 and
                         snapshot["member_set"] == ({host_puid} if host_puid else set())), None)
        host_leave_notifications = _notifications(
            host, lobby_id, start_time=leave_call_time,
            end_time=terminal_call_time)

    if leave_criterion["status"] == STATUS_PASSED and not host_one:
        leave_criterion = _criterion(
            "client_leave_success", STATUS_UNPROVEN,
            "the client Leave callback succeeded, but the host did not explicitly enumerate "
            "the resulting one-member roster",
            leave_criterion["evidence"])
    elif leave_criterion["status"] == STATUS_PASSED and host_one:
        leave_criterion["reason"] = (
            "the client Leave callback succeeded and the host subsequently enumerated only itself")
        leave_criterion["evidence"].extend(
            _event_ref("host", record, "post-leave host roster")
            for record in host_one["records"])
    criteria.append(leave_criterion)

    notification_evidence = [
        *[_event_ref("host", record, "post-join lobby/member notification")
          for record in host_join_notifications],
        *[_event_ref("client", record, "post-join lobby/member notification")
          for record in client_join_notifications],
        *[_event_ref("host", record, "post-leave lobby/member notification")
          for record in host_leave_notifications],
    ]
    raw_notification_sets = (
        host_join_notifications, client_join_notifications, host_leave_notifications)
    notification_sets = (
        _membership_notifications(host_join_notifications, client_puid, 0),
        _membership_notifications(client_join_notifications, client_puid, 0),
        _membership_notifications(host_leave_notifications, client_puid, 1),
    )
    if all(notification_sets) and all(
            record.get("_tick_proof") and record.get("_registration_proof")
            for records in notification_sets for record in records):
        notification_criterion = _criterion(
            "appropriate_lobby_member_notifications", STATUS_PASSED,
            "both roles received a Tick-delivered join update and the host received a "
            "Tick-delivered leave update",
            notification_evidence)
    elif any(records and any(
            not record.get("_tick_proof") or not record.get("_registration_proof")
            for record in records)
             for records in raw_notification_sets):
        notification_criterion = _criterion(
            "appropriate_lobby_member_notifications", STATUS_FAILED,
            "an observed notification lacks a valid registration or enclosing Tick",
            notification_evidence)
    else:
        notification_criterion = _criterion(
            "appropriate_lobby_member_notifications", STATUS_UNPROVEN,
            "qualifying join signals on both roles and a host leave signal were not all observed; "
            "member-attribute updates alone do not prove membership changes",
            notification_evidence)
    criteria.append(notification_criterion)

    terminal_criterion = _operation_criterion(
        "host_destroy_success", "host", terminal_operation,
        lobby_id if _valid_lobby(lobby_id) else None)
    if terminal_criterion["status"] == STATUS_PASSED and destroy_operation is not None:
        terminal_criterion["reason"] = "the owner completed DestroyLobby"
        terminal_criterion["terminal_mode"] = "EOS_Lobby_DestroyLobby"
    elif terminal_criterion["status"] == STATUS_PASSED and owner_leave_operation is not None:
        proxy_call_id = owner_leave_operation.get("call", {}).get("event_id")
        lifecycle_operation = owner_leave_terminals.get(proxy_call_id)
        if host_one is None:
            terminal_criterion = _criterion(
                "host_destroy_success", STATUS_UNPROVEN,
                "the owner Leave succeeded, but no authoritative one-member host roster precedes "
                "the terminal boundary",
                terminal_criterion["evidence"], terminal_mode="EOS_Lobby_LeaveLobby")
        elif lifecycle_operation is None:
            terminal_criterion = _criterion(
                "host_destroy_success", STATUS_UNPROVEN,
                "the owner Leave succeeded, but the proxy operation cannot be bound uniquely to "
                "an emulator lifecycle Leave",
                terminal_criterion["evidence"], terminal_mode="EOS_Lobby_LeaveLobby")
        else:
            lifecycle_evidence = [
                _lifecycle_event_ref("host", lifecycle_operation.get("call"),
                                     "emulator Leave call"),
                _lifecycle_event_ref("host", lifecycle_operation.get("terminal"),
                                     "post-close terminal removal"),
                _lifecycle_event_ref("host", lifecycle_operation.get("return"),
                                     "emulator Leave return"),
                _lifecycle_event_ref("host", lifecycle_operation.get("callback"),
                                     "emulator Leave completion"),
            ]
            if lifecycle_operation["status"] == STATUS_PASSED:
                terminal_criterion["reason"] = (
                    "the sole owner completed Leave after a one-member roster, and the emulator "
                    "recorded one correlated post-close terminal removal")
                terminal_criterion["terminal_mode"] = "EOS_Lobby_LeaveLobby"
                terminal_criterion["evidence"].extend(lifecycle_evidence)
            elif lifecycle_operation["status"] == STATUS_FAILED:
                terminal_criterion = _criterion(
                    "host_destroy_success", STATUS_FAILED,
                    lifecycle_operation["reason"],
                    terminal_criterion["evidence"] + lifecycle_evidence,
                    terminal_mode="EOS_Lobby_LeaveLobby")
            else:
                terminal_criterion = _criterion(
                    "host_destroy_success", STATUS_UNPROVEN,
                    lifecycle_operation["reason"],
                    terminal_criterion["evidence"] + lifecycle_evidence,
                    terminal_mode="EOS_Lobby_LeaveLobby")
    criteria.append(terminal_criterion)

    callback_criterion = _callback_criterion([
        ("host_create", create_operation),
        ("client_find", discovery["operation"] if discovery else None),
        ("client_join", join_operation),
        ("client_leave", client_leave_operation),
        ("host_terminal", terminal_operation),
    ])
    criteria.append(callback_criterion)

    status = _status(item["status"] for item in criteria)
    return {
        "cycle": index,
        "status": status,
        "lobby_id": lobby_id if _valid_lobby(lobby_id) else None,
        "start_time_us": start_time,
        "end_time_us": (
            terminal_operation.get("callback", {}).get("time_us")
            if terminal_operation else None),
        "criteria": criteria,
    }


def _criterion_by_id(cycle: dict[str, Any], identifier: str) -> dict[str, Any]:
    return next(item for item in cycle["criteria"] if item["criterion"] == identifier)


def _aggregate_cycle_criterion(identifier: str, cycles: list[dict[str, Any]],
                               selected: Optional[list[dict[str, Any]]]) -> dict[str, Any]:
    if selected:
        return _criterion(
            identifier, STATUS_PASSED,
            f"all {REQUIRED_CYCLES} cycles in the selected consecutive window passed",
            [], cycles=[cycle["cycle"] for cycle in selected])
    statuses = [_criterion_by_id(cycle, identifier)["status"] for cycle in cycles]
    if len(cycles) >= REQUIRED_CYCLES and STATUS_FAILED in statuses:
        return _criterion(
            identifier, STATUS_FAILED,
            "at least one attempted cycle contains explicit contradictory evidence and no "
            "consecutive ten-cycle passing window exists")
    return _criterion(
        identifier, STATUS_UNPROVEN,
        f"no consecutive window of {REQUIRED_CYCLES} fully proven cycles exists")


def _all_callback_boundaries(
        host: ParsedProxy, client: ParsedProxy,
        cycle_aggregate: dict[str, Any]) -> dict[str, Any]:
    """Audit every observed Lobby async operation, not just the selected window."""
    violations: list[str] = []
    incomplete: list[str] = []
    evidence: list[dict[str, Any]] = []
    observed = 0
    for role, trace in (("host", host), ("client", client)):
        for function in sorted(ASYNC_FUNCTIONS):
            function_records = trace.matching(function)
            calls_by_event = {
                record.get("event_id"): record for record in function_records
                if record.get("direction") == "call"
            }
            for record in function_records:
                if record.get("direction") not in {"return", "callback"}:
                    continue
                bound_call = calls_by_event.get(record.get("correlation_id"))
                if (not bound_call or
                        bound_call.get("correlation_id") != bound_call.get("event_id") or
                        record.get("request_order") != bound_call.get("order")):
                    violations.append(
                        f"{role} {function} has an orphan or misbound "
                        f"{record.get('direction')} at order {record.get('order')}")
            for ordinal, operation in enumerate(_async_operations(trace, function), 1):
                observed += 1
                label = f"{role} {function}#{ordinal}"
                returned = operation.get("return")
                callback = operation.get("callback")
                evidence.extend([
                    _event_ref(role, returned, f"{label} API return boundary"),
                    _event_ref(role, callback, f"{label} completion"),
                ])
                if operation.get("return_count", 0) > 1 or \
                        operation.get("callback_count", 0) > 1:
                    violations.append(f"{label} has duplicate return/completion records")
                    continue
                if not operation.get("binding_valid") or not operation.get("boundary_valid"):
                    violations.append(f"{label}: {operation.get('reason')}")
                    continue
                if returned and callback and \
                        callback.get("order", 0) < returned.get("order", 0):
                    violations.append(f"{label} completed before its API return")
                    continue
                if not returned or not callback or not operation.get("later_tick"):
                    incomplete.append(label)

    if violations:
        return _criterion(
            "callbacks_deferred_to_later_tick", STATUS_FAILED,
            "at least one observed Lobby async operation violated its return boundary: " +
            "; ".join(violations), evidence,
            observed_async_operation_count=observed,
            violations=violations, incomplete=incomplete)
    if incomplete:
        return _criterion(
            "callbacks_deferred_to_later_tick", STATUS_UNPROVEN,
            "later-Tick proof is incomplete for observed operations: " +
            ", ".join(incomplete), evidence,
            observed_async_operation_count=observed, incomplete=incomplete)
    result = dict(cycle_aggregate)
    result["reason"] = (
        cycle_aggregate["reason"] +
        f"; all {observed} observed Lobby async operations also respected a later Tick")
    result["observed_async_operation_count"] = observed
    return result


def _identity_criterion(role: str, proxy: ParsedProxy, lifecycle: ParsedLifecycle,
                        relevant_functions: set[str]) -> tuple[dict[str, Any], Optional[str]]:
    relevant_calls = [
        record for record in proxy.records
        if record.get("function") in relevant_functions and
        record.get("direction") == "call"
    ]
    local_users = {
        record.get("local_user") for record in relevant_calls
        if record.get("local_user") is not None
    }
    missing_local_user_count = sum(
        record.get("local_user") is None for record in relevant_calls)
    invalid = sorted(str(value) for value in local_users if not _valid_puid(value))
    valid = sorted(value for value in local_users if _valid_puid(value))
    evidence: list[dict[str, Any]] = []
    for record in proxy.records:
        if record.get("direction") == "call" and record.get("local_user") in valid:
            evidence.append(_event_ref(role, record, "stable local PUID used by Lobby API"))
            if len(evidence) >= 3:
                break
    if invalid or missing_local_user_count or len(valid) > 1 or lifecycle.login_failures:
        return (_criterion(
            f"{role}_stable_valid_product_user_id", STATUS_FAILED,
            "the traces contain an invalid/unavailable or changing local ProductUserId",
            evidence, observed_tokens=valid, invalid_tokens=invalid,
            missing_local_user_call_count=missing_local_user_count,
            lifecycle_login_failures=lifecycle.login_failures), None)
    if (len(valid) != 1 or len(lifecycle.login_puids) != 1 or
            lifecycle.run_starts != 1):
        return (_criterion(
            f"{role}_stable_valid_product_user_id", STATUS_UNPROVEN,
            "one successful Connect login, one run start, and one stable run-keyed Lobby PUID "
            "were not all observed",
            evidence, observed_tokens=valid,
            missing_local_user_call_count=missing_local_user_count,
            lifecycle_login_tokens=sorted(lifecycle.login_puids),
            run_start_count=lifecycle.run_starts), valid[0] if len(valid) == 1 else None)
    return (_criterion(
        f"{role}_stable_valid_product_user_id", STATUS_PASSED,
        "one Connect login succeeded and every relevant Lobby call used one valid run-keyed PUID",
        evidence, product_user_id=valid[0],
        relevant_lobby_call_count=len(relevant_calls)), valid[0])


def _scan_unity_log(path: pathlib.Path) -> dict[str, Any]:
    result: dict[str, Any] = {
        "path": str(path), "present": path.is_file(), "sha256": None,
        "byte_count": 0, "stable_during_read": False, "error": None,
        "explicit_crash_markers": [],
    }
    if not path.is_file():
        return result
    try:
        before, stream = _open_stable(path)
        digest = hashlib.sha256()
        byte_count = 0
        tail = b""
        markers: set[str] = set()
        with stream:
            for block in iter(lambda: stream.read(1024 * 1024), b""):
                digest.update(block)
                byte_count += len(block)
                scan = tail + block
                markers.update(
                    match.group(0).decode("ascii", errors="replace")
                    for match in CRASH_BYTES_RE.finditer(scan))
                tail = scan[-64:]
        after = path.stat()
        stable = (
            before.st_size == after.st_size and
            before.st_mtime_ns == after.st_mtime_ns and
            byte_count == before.st_size)
        if not stable:
            raise EvidenceError(f"Unity log changed while it was being analyzed: {path}")
    except (EvidenceError, OSError) as error:
        result["error"] = str(error)
        return result
    result["byte_count"] = byte_count
    result["sha256"] = digest.hexdigest().upper()
    result["stable_during_read"] = True
    result["explicit_crash_markers"] = sorted(markers)[:20]
    return result


def _proxy_close_status(proxy: ParsedProxy) -> str:
    pairs: dict[str, tuple[dict[str, Any], dict[str, Any]]] = {}
    initialize_calls = proxy.matching("EOS_Initialize", "call")
    initialize_returns = proxy.matching("EOS_Initialize", "return")
    if not initialize_calls and not initialize_returns:
        return STATUS_UNPROVEN
    # EOS_Initialize is a generic call-only trampoline in the fixed proxy.  Its
    # result cannot be decoded without changing the ABI-transparent path.
    if len(initialize_calls) != 1 or initialize_returns:
        return STATUS_FAILED
    initialize_call = initialize_calls[0]
    if initialize_call.get("correlation_id") != initialize_call.get("event_id"):
        return STATUS_FAILED
    for function in ("EOS_Platform_Release", "EOS_Shutdown"):
        calls = proxy.matching(function, "call")
        returns = proxy.matching(function, "return")
        if not calls and not returns:
            return STATUS_UNPROVEN
        if len(calls) != 1 or len(returns) != 1:
            return STATUS_FAILED
        call, returned = calls[0], returns[0]
        if (call.get("correlation_id") != call.get("event_id") or
                returned.get("correlation_id") != call.get("event_id") or
                returned.get("request_order") != call.get("order") or
                returned.get("order", 0) <= call.get("order", 0)):
            return STATUS_FAILED
        if function == "EOS_Shutdown" and not _success(returned):
            return STATUS_FAILED
        pairs[function] = (call, returned)
    release = pairs["EOS_Platform_Release"]
    shutdown = pairs["EOS_Shutdown"]
    if not (initialize_call.get("order", 0) < release[0].get("order", 0) <
            release[1].get("order", 0) < shutdown[0].get("order", 0) <
            shutdown[1].get("order", 0)):
        return STATUS_FAILED
    return STATUS_PASSED


def _utc_microseconds(value: Any) -> Optional[int]:
    if not isinstance(value, str) or not re.fullmatch(
            r"\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d{1,6})?Z", value):
        return None
    try:
        parsed = dt.datetime.fromisoformat(value[:-1] + "+00:00")
    except ValueError:
        return None
    if parsed.utcoffset() != dt.timedelta(0):
        return None
    delta = parsed - dt.datetime(1970, 1, 1, tzinfo=dt.timezone.utc)
    return ((delta.days * 86400 + delta.seconds) * 1_000_000 +
            delta.microseconds)


def _resource_process_identity(value: Any) -> Optional[dict[str, Any]]:
    if (not isinstance(value, dict) or
            set(value) != {"creation_time_100ns", "image_path"}):
        return None
    creation = value.get("creation_time_100ns")
    image = value.get("image_path")
    if (not isinstance(creation, int) or isinstance(creation, bool) or creation <= 0 or
            not isinstance(image, str) or not image or len(image) > 32767 or
            not ntpath.isabs(image)):
        return None
    return {
        "creation_time_100ns": creation,
        "image_path": ntpath.normcase(ntpath.normpath(image)),
    }


def _resource_check(path: Optional[pathlib.Path], run_id: Optional[str],
                    role_pids: dict[str, Optional[int]],
                    selected: Optional[list[dict[str, Any]]]) -> dict[str, Any]:
    base = {
        "path": str(path) if path else None,
        "present": bool(path and path.is_file()),
        "sha256": None,
        "status": STATUS_UNPROVEN,
        "subclaims": {
            "clean_process_termination": STATUS_UNPROVEN,
            "deadlock_watchdog": STATUS_UNPROVEN,
            "bounded_resource_samples": STATUS_UNPROVEN,
            "use_after_free_detector": STATUS_UNPROVEN,
        },
        "errors": [],
        "observations": {},
    }
    if path is None or not path.is_file():
        return base
    try:
        resource_bytes = _read_stable_bytes(path, "resource evidence")
        document = _json_object(resource_bytes, path, "resource evidence")
        base["sha256"] = hashlib.sha256(resource_bytes).hexdigest().upper()
    except (EvidenceError, OSError, UnicodeError, ValueError, RecursionError) as error:
        base["status"] = STATUS_FAILED
        base["errors"].append(str(error))
        return base
    if (document.get("artifact_kind") != "ror2_m6_resource_evidence" or
            document.get("schema_version") != 1):
        base["status"] = STATUS_FAILED
        base["errors"].append("resource evidence has the wrong artifact kind/schema")
        return base
    if run_id is not None and document.get("run_id") != run_id:
        base["status"] = STATUS_FAILED
        base["errors"].append("resource evidence run_id does not match the paired traces")

    roles = document.get("roles")
    bounds = document.get("bounds")
    if not isinstance(roles, dict) or not isinstance(bounds, dict):
        base["status"] = STATUS_FAILED
        base["errors"].append("resource evidence requires object-valued roles and bounds")
        return base
    if set(roles) != {"host", "client"}:
        base["status"] = STATUS_FAILED
        base["errors"].append(
            "resource evidence roles must contain exactly host and client")
        return base

    metrics = {
        "private_bytes": "max_private_bytes_growth",
        "working_set_bytes": "max_working_set_bytes_growth",
        "handle_count": "max_handle_count_growth",
    }
    resources_statuses: list[str] = []
    termination_statuses: list[str] = []
    observations: dict[str, Any] = {}
    sample_times: dict[str, dict[int, int]] = {}
    for role in ("host", "client"):
        role_doc = roles.get(role)
        required_role_fields = {"pid", "process_identity", "samples", "termination"}
        if not isinstance(role_doc, dict) or set(role_doc) != required_role_fields:
            resources_statuses.append(STATUS_FAILED)
            termination_statuses.append(STATUS_FAILED)
            base["errors"].append(
                f"{role} resource role must contain exactly "
                f"{sorted(required_role_fields)!r}")
            continue
        expected_pid = role_pids.get(role)
        pid = role_doc.get("pid")
        if (not isinstance(pid, int) or isinstance(pid, bool) or
                not 0 < pid <= MAX_WINDOWS_PID):
            resources_statuses.append(STATUS_FAILED)
            termination_statuses.append(STATUS_FAILED)
            base["errors"].append(
                f"{role} resource PID is outside the Windows DWORD range")
            continue
        if expected_pid is not None and pid != expected_pid:
            resources_statuses.append(STATUS_FAILED)
            termination_statuses.append(STATUS_FAILED)
            base["errors"].append(f"{role} resource PID does not match its trace PID")
            continue
        process_identity = _resource_process_identity(role_doc.get("process_identity"))
        if process_identity is None:
            resources_statuses.append(STATUS_FAILED)
            termination_statuses.append(STATUS_FAILED)
            base["errors"].append(
                f"{role} resource process identity is missing or malformed")
            continue
        termination = role_doc.get("termination")
        termination_fields = {"observed", "exit_code", "forced"}
        termination_valid = (
            isinstance(termination, dict) and set(termination) == termination_fields and
            isinstance(termination.get("observed"), bool))
        if termination_valid and termination.get("observed") is True:
            exit_code = termination.get("exit_code")
            forced = termination.get("forced")
            if (not isinstance(exit_code, int) or isinstance(exit_code, bool) or
                    not 0 <= exit_code <= MAX_WINDOWS_PID or
                    (forced is not None and not isinstance(forced, bool))):
                termination_valid = False
            elif exit_code == 0 and forced is False:
                termination_statuses.append(STATUS_PASSED)
            else:
                termination_statuses.append(STATUS_FAILED)
                base["errors"].append(f"{role} did not have an observed normal zero exit")
        elif (termination_valid and termination.get("observed") is False and
              termination.get("exit_code") is None and
              termination.get("forced") is None):
            termination_statuses.append(STATUS_UNPROVEN)
        else:
            termination_valid = False
        if not termination_valid:
            termination_statuses.append(STATUS_FAILED)
            base["errors"].append(f"{role} resource termination record is malformed")

        samples = role_doc.get("samples")
        if not isinstance(samples, list):
            resources_statuses.append(STATUS_UNPROVEN)
            continue
        by_cycle: dict[int, dict[str, Any]] = {}
        time_by_cycle: dict[int, int] = {}
        malformed = False
        for sample in samples:
            if not isinstance(sample, dict):
                malformed = True
                continue
            cycle = sample.get("cycle")
            if not isinstance(cycle, int) or isinstance(cycle, bool) or cycle in by_cycle:
                malformed = True
                continue
            if any(not isinstance(sample.get(metric), int) or
                   isinstance(sample.get(metric), bool) or sample.get(metric) < 0
                   for metric in metrics):
                malformed = True
                continue
            phase = sample.get("phase")
            time_us = _utc_microseconds(sample.get("time_utc"))
            expected_phase = "baseline" if cycle == 0 else f"after-cycle-{cycle}"
            if phase != expected_phase or time_us is None:
                malformed = True
                continue
            by_cycle[cycle] = sample
            time_by_cycle[cycle] = time_us
        required = set(range(0, REQUIRED_CYCLES + 1))
        if set(by_cycle) - required:
            malformed = True
        if malformed:
            resources_statuses.append(STATUS_FAILED)
            base["errors"].append(f"{role} has malformed or duplicate resource samples")
            continue
        if not required.issubset(by_cycle):
            resources_statuses.append(STATUS_UNPROVEN)
            observations[role] = {"observed_cycles": sorted(by_cycle)}
            continue
        sample_times[role] = time_by_cycle
        temporal_status = STATUS_PASSED
        ordered_times = [time_by_cycle[cycle] for cycle in sorted(required)]
        if any(current <= previous
               for previous, current in zip(ordered_times, ordered_times[1:])):
            temporal_status = STATUS_FAILED
            base["errors"].append(
                f"{role} resource sample timestamps are not strictly increasing")
        elif not selected or len(selected) != REQUIRED_CYCLES:
            temporal_status = STATUS_UNPROVEN
        else:
            cycle_starts = [cycle.get("start_time_us") for cycle in selected]
            cycle_ends = [cycle.get("end_time_us") for cycle in selected]
            if any(not isinstance(value, int) for value in cycle_starts + cycle_ends):
                temporal_status = STATUS_UNPROVEN
            else:
                timing_violations: list[str] = []
                if time_by_cycle[0] >= cycle_starts[0]:
                    timing_violations.append("baseline is not before the selected window")
                for position in range(1, REQUIRED_CYCLES + 1):
                    sample_time = time_by_cycle[position]
                    if sample_time < cycle_ends[position - 1]:
                        timing_violations.append(
                            f"cycle {position} sample precedes its terminal callback")
                    if (position < REQUIRED_CYCLES and
                            sample_time >= cycle_starts[position]):
                        timing_violations.append(
                            f"cycle {position} sample is not before the next cycle")
                if timing_violations:
                    temporal_status = STATUS_FAILED
                    base["errors"].extend(
                        f"{role}: {violation}" for violation in timing_violations)
        exceeded: list[str] = []
        role_observation: dict[str, Any] = {
            "observed_cycles": sorted(by_cycle),
            "process_identity": process_identity,
            "sample_time_us": time_by_cycle,
            "temporal_binding_status": temporal_status,
            "selected_capture_cycles": (
                [cycle["cycle"] for cycle in selected] if selected else []),
        }
        for metric, bound_name in metrics.items():
            bound = bounds.get(bound_name)
            if not isinstance(bound, int) or isinstance(bound, bool) or bound < 0:
                exceeded.append(f"invalid {bound_name}")
                continue
            baseline = by_cycle[0][metric]
            peak = max(by_cycle[cycle][metric] for cycle in required)
            growth = peak - baseline
            role_observation[metric] = {
                "baseline": baseline,
                "peak": peak,
                "peak_growth": growth,
                "allowed_peak_growth": bound,
            }
            if growth > bound:
                exceeded.append(metric)
        observations[role] = role_observation
        if exceeded or temporal_status == STATUS_FAILED:
            resources_statuses.append(STATUS_FAILED)
            if exceeded:
                base["errors"].append(
                    f"{role} resource bounds failed: {', '.join(exceeded)}")
        elif temporal_status == STATUS_UNPROVEN:
            resources_statuses.append(STATUS_UNPROVEN)
        else:
            resources_statuses.append(STATUS_PASSED)

    if set(sample_times) == {"host", "client"} and any(
            sample_times["host"][cycle] != sample_times["client"][cycle]
            for cycle in range(0, REQUIRED_CYCLES + 1)):
        resources_statuses = [STATUS_FAILED, STATUS_FAILED]
        base["errors"].append(
            "host/client resource samples were not captured as one paired observation")

    base["subclaims"]["clean_process_termination"] = _status(termination_statuses)
    base["subclaims"]["bounded_resource_samples"] = _status(resources_statuses)
    base["observations"] = observations

    watchdog = document.get("deadlock_watchdog")
    if isinstance(watchdog, dict):
        timeout = watchdog.get("timeout_seconds")
        exit_codes = watchdog.get("observed_exit_codes")
        if (watchdog.get("status") == STATUS_PASSED and
                isinstance(timeout, (int, float)) and not isinstance(timeout, bool) and
                math.isfinite(timeout) and 0 < timeout <= 3600 and
                watchdog.get("scope") == "ten_cycle_sequence" and
                isinstance(exit_codes, dict) and
                set(exit_codes) == {"host", "client"} and
                all(isinstance(exit_codes[role], int) and
                    not isinstance(exit_codes[role], bool) and exit_codes[role] == 0
                    for role in ("host", "client")) and
                selected is not None and len(selected) == REQUIRED_CYCLES and
                set(sample_times) == {"host", "client"} and
                all(observations.get(role, {}).get("temporal_binding_status") == STATUS_PASSED
                    for role in ("host", "client"))):
            base["subclaims"]["deadlock_watchdog"] = STATUS_PASSED
        elif watchdog.get("status") == STATUS_PASSED:
            base["subclaims"]["deadlock_watchdog"] = STATUS_FAILED
            base["errors"].append(
                "passed deadlock watchdog lacks a bound ten-cycle sample series and exact exits")
        elif watchdog.get("status") == STATUS_FAILED:
            base["subclaims"]["deadlock_watchdog"] = STATUS_FAILED

    uaf = document.get("use_after_free_detector")
    if isinstance(uaf, dict):
        if uaf.get("status") == STATUS_FAILED:
            base["subclaims"]["use_after_free_detector"] = STATUS_FAILED
        elif (uaf.get("status") == STATUS_PASSED and
              isinstance(uaf.get("detector"), str) and uaf.get("detector") and
              uaf.get("scope") == "both_ror2_processes_full_capture"):
            evidence_name = uaf.get("evidence_file")
            expected_sha = uaf.get("evidence_sha256")
            detector_exit = uaf.get("detector_exit_code")
            if (not isinstance(evidence_name, str) or not evidence_name or
                    not isinstance(expected_sha, str) or
                    not re.fullmatch(r"[0-9A-Fa-f]{64}", expected_sha) or
                    not isinstance(detector_exit, int) or
                    isinstance(detector_exit, bool) or detector_exit != 0):
                base["errors"].append(
                    "passed UAF evidence lacks a detector log hash and zero detector exit")
            else:
                try:
                    detector_path = pathlib.Path(evidence_name)
                    if not detector_path.is_absolute() and path is not None:
                        detector_path = path.resolve().parent / detector_path
                    detector_path = detector_path.resolve()
                    detector_safe = detector_path.is_file() and not detector_path.is_symlink()
                except (OSError, ValueError) as error:
                    detector_safe = False
                    base["errors"].append(
                        f"could not resolve UAF detector evidence path: {error}")
                if not detector_safe:
                    base["errors"].append("UAF detector evidence file is missing or unsafe")
                else:
                    try:
                        detector_bytes = _read_stable_bytes(
                            detector_path, "UAF detector evidence")
                    except EvidenceError as error:
                        base["errors"].append(str(error))
                        detector_bytes = None
                    actual_sha = (
                        hashlib.sha256(detector_bytes).hexdigest().upper()
                        if detector_bytes is not None else None)
                    base["observations"]["use_after_free_detector"] = {
                        "detector": uaf.get("detector"),
                        "evidence_file": str(detector_path),
                        "evidence_sha256": actual_sha,
                        "detector_exit_code": detector_exit,
                        "admissibility": (
                            "unproven: resource schema version 1 is not the controller-bound "
                            "per-role native ASan contract"),
                    }
                    if actual_sha is not None and actual_sha.upper() != expected_sha.upper():
                        base["subclaims"]["use_after_free_detector"] = STATUS_FAILED
                        base["errors"].append("UAF detector evidence hash mismatch")

    base["status"] = _status(base["subclaims"].values())
    if base["errors"]:
        base["status"] = STATUS_FAILED
    return base


def _manifest_binding(root: pathlib.Path, inputs: dict[str, dict[str, Any]],
                      control_binding: dict[str, Any]) -> dict[str, Any]:
    path = root / "audit" / "final-manifest.json"
    result = {
        "present": path.is_file(), "path": str(path),
        "status": STATUS_UNPROVEN, "sha256": None, "errors": [],
    }
    if not path.is_file():
        if control_binding.get("controller_status") == "finalized":
            result["status"] = STATUS_FAILED
            result["errors"].append(
                "controller state is finalized but the final manifest is missing")
        return result
    try:
        manifest_bytes = _read_stable_bytes(path, "final manifest")
        manifest = _json_object(manifest_bytes, path, "final manifest")
        result["sha256"] = hashlib.sha256(manifest_bytes).hexdigest().upper()
    except EvidenceError as error:
        result["status"] = STATUS_FAILED
        result["errors"].append(str(error))
        return result
    manifest_schema = manifest.get("schema_version")
    if (manifest.get("artifact_kind") != "ror2_m6_final_manifest" or
            manifest_schema not in {1, 2}):
        result["status"] = STATUS_FAILED
        result["errors"].append("final manifest has the wrong artifact kind/schema")
        return result
    controller_status = control_binding.get("controller_status")
    expected_manifest_sha = control_binding.get("final_manifest_sha256")
    if controller_status != "finalized":
        result["errors"].append(
            "final manifest exists but controller state is not finalized")
    elif (not isinstance(expected_manifest_sha, str) or
          result["sha256"] != expected_manifest_sha):
        result["errors"].append(
            "final manifest hash does not match finalized controller state")
    if not _same_path(manifest.get("artifact_root"), root):
        result["errors"].append("final manifest artifact_root does not match this capture")
    execution_profile = control_binding.get(
        "execution_profile", ASAN_EXECUTION_PROFILE)
    if not _fixed_pins_match(
            manifest.get("expected_sha256"), manifest_schema, execution_profile):
        result["errors"].append("final manifest does not carry this validator's fixed M6 pins")
    if (control_binding.get("expected_sha256") is not None and
            manifest.get("expected_sha256") != control_binding.get("expected_sha256")):
        result["errors"].append("final manifest hash pins differ from the controller contract")
    if manifest_schema != control_binding.get("schema_version"):
        result["errors"].append("final manifest schema differs from the controller contract")
    if execution_profile == RELEASE_EXECUTION_PROFILE:
        if manifest.get("execution_profile") != RELEASE_EXECUTION_PROFILE:
            result["errors"].append(
                "Release final manifest does not carry its explicit execution profile")
        if manifest.get("detector_contract") != RELEASE_DETECTOR_CONTRACT:
            result["errors"].append(
                "Release final manifest does not explicitly disclaim a live detector")
        if "asan_detector_contract" in manifest:
            result["errors"].append(
                "Release final manifest must not contain an ASan detector contract")
    elif control_binding.get("controller_pin_revision") == "current_schema_v2_geometry":
        if manifest.get("execution_profile") != ASAN_EXECUTION_PROFILE:
            result["errors"].append(
                "current ASan final manifest does not carry its explicit execution profile")
        release_only_manifest_fields = {"detector_contract", "memory_safety_contract"}
        present_release_fields = sorted(release_only_manifest_fields.intersection(manifest))
        if present_release_fields:
            result["errors"].append(
                "current ASan final manifest contains Release-only fields: " +
                ", ".join(present_release_fields))
    capture_plan_input = inputs.get("capture_plan")
    if (not isinstance(capture_plan_input, dict) or
            manifest.get("capture_plan_sha256") != capture_plan_input.get("sha256")):
        result["errors"].append("final manifest capture-plan binding is incorrect")
    missing_expected = manifest.get("missing_expected_artifacts")
    if not isinstance(missing_expected, list) or missing_expected:
        result["errors"].append("final manifest reports missing expected capture artifacts")
    artifacts = manifest.get("artifacts")
    if not isinstance(artifacts, list):
        result["errors"].append("final manifest artifacts must be an array")
        artifacts = []
    indexed: dict[str, dict[str, Any]] = {}
    malformed_artifacts = False
    for item in artifacts:
        if not isinstance(item, dict) or not isinstance(item.get("relative_path"), str):
            malformed_artifacts = True
            continue
        relative = item["relative_path"]
        if relative in indexed:
            malformed_artifacts = True
            continue
        indexed[relative] = item
    if malformed_artifacts:
        result["errors"].append("final manifest artifacts contain malformed or duplicate entries")
    for key, observed in inputs.items():
        relative = observed.get("relative_path")
        expected = indexed.get(relative)
        if not expected:
            result["errors"].append(f"final manifest does not bind {relative}")
            continue
        if (expected.get("sha256") != observed.get("sha256") or
                expected.get("byte_count") != observed.get("byte_count")):
            result["errors"].append(f"final manifest binding changed for {relative}")
    result["schema_version"] = manifest_schema
    result["status"] = STATUS_FAILED if result["errors"] else STATUS_PASSED
    return result


def _parse_simple_ini(content: bytes, path: pathlib.Path) -> dict[str, str]:
    values: dict[str, str] = {}
    try:
        text = content.decode("utf-8")
    except UnicodeError as error:
        raise EvidenceError(f"could not decode INI {path}: {error}") from error
    for line_number, line in enumerate(text.splitlines(), 1):
        stripped = line.strip()
        if not stripped or stripped.startswith(("#", ";")):
            continue
        if "=" not in stripped:
            raise EvidenceError(f"invalid INI line {line_number} in {path}")
        key, value = stripped.split("=", 1)
        key = key.strip()
        if not key or key in values:
            raise EvidenceError(f"invalid or duplicate INI key at line {line_number} in {path}")
        values[key] = value.strip()
    return values


def _small_input(path: pathlib.Path, relative_path: str) -> tuple[dict[str, Any], bytes]:
    content = _read_stable_bytes(path, relative_path)
    return ({
        "path": str(path),
        "relative_path": relative_path,
        "byte_count": len(content),
        "sha256": hashlib.sha256(content).hexdigest().upper(),
        "stable_during_read": True,
    }, content)


def _same_path(left: Any, right: pathlib.Path) -> bool:
    return isinstance(left, str) and os.path.normcase(os.path.abspath(left)) == \
        os.path.normcase(os.path.abspath(str(right)))


def _fixed_pins_match(value: Any, schema_version: int,
                      execution_profile: str = ASAN_EXECUTION_PROFILE) -> bool:
    if execution_profile == RELEASE_EXECUTION_PROFILE:
        return schema_version == 2 and value == EXPECTED_RELEASE_CONTROLLER_SHA256
    if schema_version == 2:
        return value in (
            EXPECTED_CONTROLLER_SHA256,
            PREVIOUS_SCHEMA_V2_CONTROLLER_SHA256,
            LEGACY_SCHEMA_V2_CONTROLLER_SHA256,
        )
    if schema_version == 1:
        return value == LEGACY_CONTROLLER_SHA256
    return False


def _controller_pin_revision(value: Any, schema_version: int,
                             execution_profile: str = ASAN_EXECUTION_PROFILE
                             ) -> Optional[str]:
    if (schema_version == 2 and execution_profile == RELEASE_EXECUTION_PROFILE and
            value == EXPECTED_RELEASE_CONTROLLER_SHA256):
        return "current_schema_v3_release"
    if schema_version == 2 and value == EXPECTED_CONTROLLER_SHA256:
        return "current_schema_v2_geometry"
    if schema_version == 2 and value in (
            PREVIOUS_SCHEMA_V2_CONTROLLER_SHA256,
            LEGACY_SCHEMA_V2_CONTROLLER_SHA256):
        return "legacy_schema_v2_geometry"
    if schema_version == 1 and value == LEGACY_CONTROLLER_SHA256:
        return "legacy_schema_v1"
    return None


def _asan_options(prefix: pathlib.Path) -> str:
    value = str(prefix)
    return (
        "abort_on_error=1:allocator_may_return_null=0:detect_leaks=0:exitcode=86:"
        f'halt_on_error=1:log_path="{value}":print_summary=1:verbosity=1')


def _canonical_ini_decimal(value: Any, minimum: int, maximum: int) -> Optional[int]:
    if (not isinstance(value, str) or not re.fullmatch(r"0|[1-9][0-9]*", value)):
        return None
    parsed = int(value)
    return parsed if minimum <= parsed <= maximum else None


def _is_reparse_or_symlink(path: pathlib.Path) -> bool:
    try:
        metadata = os.lstat(path)
        attributes = getattr(metadata, "st_file_attributes", 0)
        return (stat.S_ISLNK(metadata.st_mode) or bool(
            attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT))
    except OSError:
        return True


def _canonical_sha256(value: dict[str, Any]) -> str:
    rendered = json.dumps(
        value, sort_keys=True, separators=(",", ":"), ensure_ascii=False).encode("utf-8")
    return hashlib.sha256(rendered).hexdigest().upper()


def _control_binding(paths: dict[str, pathlib.Path], host: ParsedProxy,
                     client: ParsedProxy, host_lifecycle: ParsedLifecycle,
                     client_lifecycle: ParsedLifecycle,
                     inputs: dict[str, dict[str, Any]]) -> dict[str, Any]:
    required = {
        "capture_plan": (paths["capture_plan"], "capture-plan.json"),
        "host_runtime": (paths["host_runtime"], "host/run/runtime.json"),
        "client_runtime": (paths["client_runtime"], "client/run/runtime.json"),
        "launch_manifest": (paths["launch_manifest"], "launch/launch-manifest.ini"),
        "controller_state": (paths["controller_state"], "m6-controller-state.json"),
    }
    missing = [relative for path, relative in required.values() if not path.is_file()]
    result: dict[str, Any] = {
        "status": STATUS_UNPROVEN if missing else STATUS_PASSED,
        "missing": missing,
        "errors": [],
    }
    if missing:
        return result
    try:
        payloads: dict[str, bytes] = {}
        for key, (path, relative) in required.items():
            metadata, payloads[key] = _small_input(path, relative)
            # The controller state changes after the pre-finalize manifest hash
            # is taken and is intentionally outside that manifest's allowlist.
            if key != "controller_state":
                inputs[key] = metadata
            else:
                result["controller_state_input"] = metadata
        plan = _json_object(payloads["capture_plan"], paths["capture_plan"], "capture plan")
        host_runtime = _json_object(
            payloads["host_runtime"], paths["host_runtime"], "host runtime metadata")
        client_runtime = _json_object(
            payloads["client_runtime"], paths["client_runtime"], "client runtime metadata")
        launch = _parse_simple_ini(payloads["launch_manifest"], paths["launch_manifest"])
        controller_state = _json_object(
            payloads["controller_state"], paths["controller_state"], "controller state")
    except (EvidenceError, OSError, UnicodeError) as error:
        result["status"] = STATUS_FAILED
        result["errors"].append(str(error))
        return result

    plan_schema = plan.get("schema_version")
    options = plan.get("prepare_options")
    if (plan.get("artifact_kind") != "ror2_m6_capture_plan" or
            plan_schema not in {1, 2} or not isinstance(options, dict)):
        result["errors"].append("capture plan has the wrong kind/schema/options")
        options = {}
        plan_schema = None
    run_id = options.get("run_label")
    host_instance = options.get("host_instance")
    client_instance = options.get("client_instance")
    for label, value in (
            ("run_label", run_id),
            ("host_instance", host_instance),
            ("client_instance", client_instance)):
        if not isinstance(value, str) or not TRACE_LABEL_RE.fullmatch(value):
            result["errors"].append(f"capture plan {label} is invalid")
    run_id = run_id if isinstance(run_id, str) else None
    host_instance = host_instance if isinstance(host_instance, str) else None
    client_instance = client_instance if isinstance(client_instance, str) else None
    top_level_profile = plan.get("execution_profile")
    options_profile = options.get("execution_profile")
    valid_execution_profiles = {ASAN_EXECUTION_PROFILE, RELEASE_EXECUTION_PROFILE}
    if (top_level_profile is not None and
            top_level_profile not in valid_execution_profiles):
        result["errors"].append("capture plan execution profile is invalid")
    if options_profile is not None and options_profile not in valid_execution_profiles:
        result["errors"].append("capture plan prepare-options execution profile is invalid")
    if (top_level_profile is not None and options_profile is not None and
            top_level_profile != options_profile):
        result["errors"].append(
            "capture plan execution profiles disagree")
    execution_profile = (
        top_level_profile
        if top_level_profile in valid_execution_profiles
        else options_profile
        if options_profile in valid_execution_profiles
        else ASAN_EXECUTION_PROFILE)
    if execution_profile == RELEASE_EXECUTION_PROFILE:
        if (plan.get("execution_profile") != RELEASE_EXECUTION_PROFILE or
                options.get("execution_profile") != RELEASE_EXECUTION_PROFILE):
            result["errors"].append(
                "Release execution profile is not explicit in plan and prepare options")
        expected_mode = RELEASE_LAUNCHER_MODE
    else:
        expected_mode = "emulator_proxy_dual_direct"
    if plan.get("mode") != expected_mode:
        result["errors"].append(
            f"capture plan is not the pinned {execution_profile} launcher mode")
    plan_pins = plan.get("expected_sha256")
    current_profile = None
    if plan_schema == 2 and plan_pins == EXPECTED_CONTROLLER_SHA256:
        current_profile = ASAN_EXECUTION_PROFILE
    elif plan_schema == 2 and plan_pins == EXPECTED_RELEASE_CONTROLLER_SHA256:
        current_profile = RELEASE_EXECUTION_PROFILE
    if current_profile is not None and (
            top_level_profile != current_profile or options_profile != current_profile):
        result["errors"].append(
            "current profile-aware capture plan execution profiles must be explicit and agree")
    pin_revision = _controller_pin_revision(
        plan_pins, plan_schema, execution_profile)
    if pin_revision is None:
        result["errors"].append("capture plan does not carry this validator's fixed M6 pins")
    selected_pins = (plan_pins if pin_revision is not None else
                     (EXPECTED_RELEASE_CONTROLLER_SHA256
                      if execution_profile == RELEASE_EXECUTION_PROFILE else
                      EXPECTED_CONTROLLER_SHA256 if plan_schema == 2 else
                      LEGACY_CONTROLLER_SHA256))
    contract = plan.get("launcher_contract")
    required_contract = {
        "proxy_trace_scope": "complete_api_stream_with_tick_order",
        "proxy_record_append": "immediate_complete_writefile",
        "emulator_trace_level": "lifecycle",
        "crossplay_backend": "EOS",
        "crossplay_forced": True,
        "exact_crossplay_argument": "--enableCrossplay",
        "secondary_monitor": 2,
        "secondary_monitor_enforced_by_launcher_mode": True,
        "monitor_argument": "-monitor 2",
        "distinct_role_paths_and_labels": True,
        "fresh_output_files_required": True,
    }
    if not isinstance(contract, dict) or any(
            contract.get(key) != value for key, value in required_contract.items()):
        result["errors"].append("capture plan launcher contract is incomplete or changed")
        contract = {}
    if pin_revision in {"current_schema_v2_geometry", "current_schema_v3_release"}:
        expected_window_maintenance = {
            "activation": "non_activating",
            "positioning": "synchronous",
            "outer_size": "dpi_aware_for_exact_1280x720_client",
            "exact_match_fast_path": "read_only_no_window_messages",
        }
        expected_final_window_verification = {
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
        }
        failed_fields = [
            "schema_version", "status", "mode", "utc_unix_ms",
            "host_pid", "client_pid", "error",
        ]
        if execution_profile == RELEASE_EXECUTION_PROFILE:
            failed_fields.extend([
                "execution_profile", "detector_contract", "memory_safety_contract",
                "asan_runtime_required", "asan_options_injected",
                "host_asan_dynamic_runtime_loaded",
                "client_asan_dynamic_runtime_loaded",
            ])
        expected_failed_manifest = {
            "schema_version": (
                3 if execution_profile == RELEASE_EXECUTION_PROFILE else 2),
            "field_set": failed_fields,
            "prelaunch_pids": "both_zero",
            "post_creation_geometry_failure_pids": (
                "both_distinct_launcher_owned_uint32_process_ids"),
            "semantic_claim": "diagnostic_only",
        }
        if contract.get("launcher_binary") != {
                "sha256": selected_pins["launcher"],
                "byte_count": EXPECTED_LAUNCHER_BYTE_COUNT}:
            result["errors"].append(
                "capture plan does not bind the exact current launcher binary")
        if contract.get("window_maintenance") != expected_window_maintenance:
            result["errors"].append(
                "capture plan launcher read-only exact-window fast path changed")
        if (contract.get("final_window_verification") !=
                expected_final_window_verification):
            result["errors"].append(
                "capture plan final shared window-readiness contract changed")
        if contract.get("failed_launch_manifest") != expected_failed_manifest:
            result["errors"].append(
                "capture plan failed-launch diagnostic PID contract changed")
    if (plan_schema == 2 and plan_pins == EXPECTED_CONTROLLER_SHA256):
        if contract.get("execution_profile") != ASAN_EXECUTION_PROFILE:
            result["errors"].append(
                "current ASan launcher contract execution profile is invalid")
        release_only_contract_fields = {
            "detector_contract", "memory_safety_contract", "asan_runtime_required",
            "asan_options_injected", "asan_dynamic_runtime_loaded_required", "process_exit",
        }
        present_release_fields = sorted(release_only_contract_fields.intersection(contract))
        if present_release_fields:
            result["errors"].append(
                "current ASan launcher contract contains Release-only fields: " +
                ", ".join(present_release_fields))
    if execution_profile == RELEASE_EXECUTION_PROFILE:
        release_process_exit = {
            "marker_schema_version": 3,
            "monitor": "launcher_retained_process_handles",
            "host_marker": str(paths["capture_plan"].parent /
                               "host" / "detector" / "process-exit.ini"),
            "client_marker": str(paths["capture_plan"].parent /
                                 "client" / "detector" / "process-exit.ini"),
            "detector_semantic_claim": "none",
        }
        release_values = {
            "execution_profile": RELEASE_EXECUTION_PROFILE,
            "detector_contract": RELEASE_DETECTOR_CONTRACT,
            "memory_safety_contract": RELEASE_MEMORY_SAFETY_CONTRACT,
            "asan_runtime_required": False,
            "asan_options_injected": False,
            "asan_dynamic_runtime_loaded_required": False,
            "process_exit": release_process_exit,
        }
        for key, expected in release_values.items():
            if contract.get(key) != expected:
                result["errors"].append(
                    f"capture plan Release launcher contract {key} changed")
        if "asan_detector" in contract:
            result["errors"].append(
                "Release capture plan must not contain an ASan detector contract")
    if contract.get("shared_proxy_run_label") != run_id:
        result["errors"].append("launcher contract run label does not match prepare options")
    if host.run_ids != {run_id} or client.run_ids != {run_id}:
        result["errors"].append("proxy run_id does not match capture plan")
    if host.instance_ids != {host_instance} or client.instance_ids != {client_instance}:
        result["errors"].append("proxy role instance IDs do not match capture plan")
    if (host_lifecycle.instances != {host_instance} or
            client_lifecycle.instances != {client_instance}):
        result["errors"].append("lifecycle role instance IDs do not match capture plan")
    for role, runtime, instance in (
        ("host", host_runtime, host_instance),
        ("client", client_runtime, client_instance),
    ):
        if runtime.get("schema_version") != 1 or runtime.get("instance_label") != instance:
            result["errors"].append(f"{role} runtime metadata does not bind its instance")
        config = runtime.get("config")
        if not isinstance(config, dict) or config.get("trace_level") != "lifecycle":
            result["errors"].append(f"{role} runtime metadata does not prove lifecycle tracing")
        os_info = runtime.get("os")
        if not isinstance(os_info, dict) or os_info.get("name") != "windows":
            result["errors"].append(f"{role} runtime metadata is not Windows")
    if host_runtime.get("os") != client_runtime.get("os"):
        result["errors"].append("host/client runtime OS metadata differs")

    unsigned_state = dict(controller_state)
    observed_state_integrity = unsigned_state.pop("integrity_sha256", None)
    controller_status = controller_state.get("status")
    if (controller_state.get("artifact_kind") != "ror2_m6_controller_state" or
            controller_state.get("schema_version") != plan_schema or
            not isinstance(controller_status, str) or
            controller_status not in {"deployed", "restored", "finalized"}):
        result["errors"].append("controller state kind/schema/status is not capture-capable")
    if observed_state_integrity != _canonical_sha256(unsigned_state):
        result["errors"].append("controller state integrity hash is invalid")
    state_pins = controller_state.get("expected_sha256")
    if _controller_pin_revision(
            state_pins, plan_schema, execution_profile) is None:
        result["errors"].append("controller state does not carry this validator's fixed M6 pins")
    if state_pins != plan_pins:
        result["errors"].append("controller state and capture plan hash pins differ")
    if controller_state.get("prepare_options") != options:
        result["errors"].append("controller state and capture plan options differ")
    if not _same_path(controller_state.get("artifact_root"), paths["capture_plan"].parent):
        result["errors"].append("controller state artifact_root does not match this capture")
    bindings = controller_state.get("bindings")
    if (not isinstance(bindings, dict) or
            bindings.get("capture_plan") != inputs["capture_plan"]["sha256"] or
            bindings.get("launcher") != selected_pins["launcher"]):
        result["errors"].append("controller state does not bind the pinned plan/launcher")

    plan_artifacts = plan.get("artifact_paths")
    state_artifacts = controller_state.get("artifact_paths")
    critical_artifacts = {
        "capture_plan": paths["capture_plan"],
        "launch_manifest": paths["launch_manifest"],
        "host_proxy_log": paths["host_proxy"],
        "client_proxy_log": paths["client_proxy"],
        "host_unity_log": paths["host_unity"],
        "client_unity_log": paths["client_unity"],
    }
    if plan_schema == 2:
        critical_artifacts.update({
            ("host_process_exit_marker" if execution_profile == RELEASE_EXECUTION_PROFILE
             else "host_asan_exit_marker"): paths["capture_plan"].parent /
                "host" / "detector" / "process-exit.ini",
            ("client_process_exit_marker" if execution_profile == RELEASE_EXECUTION_PROFILE
             else "client_asan_exit_marker"): paths["capture_plan"].parent /
                "client" / "detector" / "process-exit.ini",
        })
    if not isinstance(plan_artifacts, dict) or not isinstance(state_artifacts, dict):
        result["errors"].append("capture plan/controller state artifact maps are missing")
    else:
        for name, expected_path in critical_artifacts.items():
            if (not _same_path(plan_artifacts.get(name), expected_path) or
                    not _same_path(state_artifacts.get(name), expected_path)):
                result["errors"].append(f"control artifacts do not bind {name}")
    legacy_launch_keys = {"status", "mode", "utc_unix_ms", "host_pid", "client_pid"}
    native_launch_keys = legacy_launch_keys | {
        "schema_version", "detector_contract", "asan_runtime_path",
        "host_asan_runtime_loaded", "client_asan_runtime_loaded",
        "host_asan_exit_marker", "client_asan_exit_marker",
        "host_asan_log_prefix", "client_asan_log_prefix",
        "host_asan_options", "client_asan_options",
        "host_process_image", "client_process_image", "process_exit_monitor",
    }
    release_launch_keys = legacy_launch_keys | {
        "schema_version", "execution_profile", "detector_contract",
        "memory_safety_contract", "asan_runtime_required", "asan_options_injected",
        "host_asan_dynamic_runtime_loaded", "client_asan_dynamic_runtime_loaded",
        "host_process_exit_marker", "client_process_exit_marker",
        "host_process_image", "client_process_image", "process_exit_monitor",
    }
    failed_launch_keys = legacy_launch_keys | {"schema_version", "error"}
    launch_status = launch.get("status")
    if plan_schema == 2 and launch_status == "failed":
        expected_launch_keys = failed_launch_keys
        if execution_profile == RELEASE_EXECUTION_PROFILE:
            expected_launch_keys |= {
                "execution_profile", "detector_contract", "memory_safety_contract",
                "asan_runtime_required", "asan_options_injected",
                "host_asan_dynamic_runtime_loaded",
                "client_asan_dynamic_runtime_loaded",
            }
    else:
        expected_launch_keys = (
            release_launch_keys if execution_profile == RELEASE_EXECUTION_PROFILE else
            native_launch_keys if plan_schema == 2 else legacy_launch_keys)
    if set(launch) != expected_launch_keys:
        result["errors"].append("launcher manifest has an inexact field set")
    expected_launch_schema = (
        "3" if execution_profile == RELEASE_EXECUTION_PROFILE else "2")
    if plan_schema == 2 and launch.get("schema_version") != expected_launch_schema:
        result["errors"].append(
            f"launcher manifest does not carry schema version {expected_launch_schema}")
    if launch.get("mode") != expected_mode:
        result["errors"].append("launcher manifest does not report the pinned dual-direct mode")
    if execution_profile == RELEASE_EXECUTION_PROFILE:
        release_ini = {
            "execution_profile": RELEASE_EXECUTION_PROFILE,
            "detector_contract": RELEASE_DETECTOR_CONTRACT,
            "memory_safety_contract": RELEASE_MEMORY_SAFETY_CONTRACT,
            "asan_runtime_required": "0",
            "asan_options_injected": "0",
            "host_asan_dynamic_runtime_loaded": "0",
            "client_asan_dynamic_runtime_loaded": "0",
        }
        for key, expected in release_ini.items():
            if launch.get(key) != expected:
                result["errors"].append(
                    f"launcher manifest Release field {key} is invalid")
    if plan_schema == 2 and launch_status == "failed":
        launch_host_pid = _canonical_ini_decimal(
            launch.get("host_pid"), 0, MAX_WINDOWS_PID)
        launch_client_pid = _canonical_ini_decimal(
            launch.get("client_pid"), 0, MAX_WINDOWS_PID)
        if (launch_host_pid is None or launch_client_pid is None or
                ((launch_host_pid == 0) != (launch_client_pid == 0)) or
                (launch_host_pid != 0 and launch_host_pid == launch_client_pid)):
            result["errors"].append(
                "failed launcher manifest PIDs are not both zero or distinct nonzero values")
            launch_host_pid = launch_host_pid if launch_host_pid is not None else -1
            launch_client_pid = launch_client_pid if launch_client_pid is not None else -1
        if not isinstance(launch.get("error"), str) or not launch["error"].strip():
            result["errors"].append("failed launcher manifest has no diagnostic error")
        result["errors"].append("launcher manifest reports a failed launch")
    else:
        if launch_status != "launched":
            result["errors"].append("launcher manifest does not report a successful launch")
        launch_host_pid = _canonical_ini_decimal(launch.get("host_pid"), 1, MAX_WINDOWS_PID)
        launch_client_pid = _canonical_ini_decimal(launch.get("client_pid"), 1, MAX_WINDOWS_PID)
        if (launch_host_pid is None or launch_client_pid is None or
                launch_host_pid == launch_client_pid):
            result["errors"].append("launcher manifest has invalid or duplicate role PIDs")
            launch_host_pid = launch_host_pid if launch_host_pid is not None else -1
            launch_client_pid = launch_client_pid if launch_client_pid is not None else -1
    if host.pids != {launch_host_pid} or client.pids != {launch_client_pid}:
        result["errors"].append("launcher PIDs do not match proxy traces")

    result.update({
        "run_id": run_id,
        "host_instance": host_instance,
        "client_instance": client_instance,
        "host_pid": launch_host_pid,
        "client_pid": launch_client_pid,
        "controller_status": controller_status,
        "schema_version": plan_schema,
        "execution_profile": execution_profile,
        "launcher_mode": expected_mode,
        "controller_pin_revision": pin_revision,
        "expected_sha256": plan_pins,
        "final_manifest_sha256": controller_state.get("final_manifest_sha256"),
    })
    if result["errors"]:
        result["status"] = STATUS_FAILED
    return result


def _native_asan_detector(
        root: pathlib.Path, paths: dict[str, pathlib.Path],
        role_pids: dict[str, Optional[int]], selected: Optional[list[dict[str, Any]]],
        trace_shutdown: str, control_binding: dict[str, Any],
        inputs: dict[str, dict[str, Any]]) -> dict[str, Any]:
    result: dict[str, Any] = {
        "contract": ASAN_DETECTOR_CONTRACT,
        "status": STATUS_UNPROVEN,
        "reason": "schema-v2 native ASan evidence is unavailable",
        "errors": [],
        "roles": {},
        "full_selected_ten_cycle_interval": bool(
            selected is not None and len(selected) == REQUIRED_CYCLES),
        "normal_proxy_and_emulator_shutdown": trace_shutdown,
    }
    if control_binding.get("execution_profile") == RELEASE_EXECUTION_PROFILE:
        result["reason"] = (
            "the live Release profile is explicitly uninstrumented; criterion 13 requires "
            "separately supplied, file-bound external safety evidence")
        return result
    if control_binding.get("schema_version") != 2:
        result["reason"] = (
            "legacy controller evidence predates asan_dynamic_native_log_v1 and remains unproven")
        return result
    if control_binding.get("status") == STATUS_FAILED:
        result["status"] = STATUS_FAILED
        result["reason"] = "the schema-v2 controller binding is invalid"
        result["errors"].append("native detector requires a valid schema-v2 controller binding")
        return result
    if control_binding.get("status") != STATUS_PASSED:
        result["reason"] = "the schema-v2 controller binding is incomplete"
        return result
    if control_binding.get("controller_pin_revision") != "current_schema_v2_geometry":
        result["reason"] = (
            "the finalized capture uses a historical schema-v2 launcher revision and remains "
            "readable but unproven under the current geometry/detector contract")
        return result

    plan_path = paths["capture_plan"]
    launch_path = paths["launch_manifest"]
    state_path = paths["controller_state"]
    final_path = root / "audit" / "final-manifest.json"
    try:
        plan = _read_json(plan_path, "capture plan")
        launch_bytes = _read_stable_bytes(launch_path, "launch manifest")
        launch = _parse_simple_ini(launch_bytes, launch_path)
        state = _read_json(state_path, "controller state")
    except EvidenceError as error:
        result["status"] = STATUS_FAILED
        result["reason"] = "the native detector control files are malformed"
        result["errors"].append(str(error))
        return result

    errors: list[str] = result["errors"]
    plan_contract = plan.get("launcher_contract")
    detector = plan_contract.get("asan_detector") if isinstance(plan_contract, dict) else None
    game_paths = plan.get("game_paths")
    artifact_paths = plan.get("artifact_paths")
    if (plan.get("schema_version") != 2 or
            not _fixed_pins_match(plan.get("expected_sha256"), 2)):
        errors.append("capture plan does not bind the fixed schema-v2 detector pins")
    if not isinstance(game_paths, dict) or not isinstance(artifact_paths, dict):
        errors.append("capture plan lacks detector game/artifact path maps")
        game_paths = {}
        artifact_paths = {}
    game_exe_value = game_paths.get("game_exe")
    runtime_value = game_paths.get("asan_runtime")
    game_exe = pathlib.Path(game_exe_value) if isinstance(game_exe_value, str) else pathlib.Path()
    runtime_path = pathlib.Path(runtime_value) if isinstance(runtime_value, str) else pathlib.Path()
    if (not isinstance(game_exe_value, str) or not game_exe.is_absolute() or
            not isinstance(runtime_value, str) or not runtime_path.is_absolute()):
        errors.append("capture plan detector game/runtime paths are not absolute")

    prefixes = {
        role: root / role / "detector" / "asan" for role in ("host", "client")
    }
    markers = {
        role: root / role / "detector" / "process-exit.ini"
        for role in ("host", "client")
    }
    options = {role: _asan_options(prefixes[role]) for role in ("host", "client")}
    expected_detector_keys = {
        "detector_contract", "launch_manifest_schema_version",
        "process_exit_marker_schema_version", "instrumented_emulator_sha256",
        "runtime_basename", "runtime_sha256", "runtime_path",
        "runtime_loaded_verification", "host_log_prefix", "client_log_prefix",
        "host_options", "client_options", "native_log_filename",
        "native_log_required_initialization_marker_count",
        "native_log_required_finding_marker_count", "native_log_max_bytes",
        "process_exit_monitor", "host_exit_marker", "client_exit_marker",
        "preexisting_runtime",
    }
    if not isinstance(detector, dict) or set(detector) != expected_detector_keys:
        errors.append("capture plan ASan detector contract has an inexact field set")
        detector = {}
    expected_detector_values = {
        "detector_contract": ASAN_DETECTOR_CONTRACT,
        "launch_manifest_schema_version": 2,
        "process_exit_marker_schema_version": 2,
        "instrumented_emulator_sha256": EXPECTED_CONTROLLER_SHA256["emulator"],
        "runtime_basename": ASAN_RUNTIME_BASENAME,
        "runtime_sha256": EXPECTED_CONTROLLER_SHA256["asan_runtime"],
        "runtime_loaded_verification": (
            "exact_process_module_path_before_launched_manifest"),
        "native_log_filename": "asan.<decimal_process_id>",
        "native_log_required_initialization_marker_count": 1,
        "native_log_required_finding_marker_count": 0,
        "native_log_max_bytes": MAX_ASAN_LOG_BYTES,
        "process_exit_monitor": "launcher_retained_process_handles",
    }
    for key, value in expected_detector_values.items():
        if detector.get(key) != value:
            errors.append(f"capture plan ASan detector {key} changed")
    if detector.get("preexisting_runtime") != plan.get("preexisting_asan_runtime"):
        errors.append("capture plan ASan pre-existing-runtime records disagree")
    if not _same_path(detector.get("runtime_path"), runtime_path):
        errors.append("capture plan ASan detector runtime path is inconsistent")
    for role in ("host", "client"):
        if not _same_path(detector.get(f"{role}_log_prefix"), prefixes[role]):
            errors.append(f"capture plan {role} ASan log prefix is inconsistent")
        if detector.get(f"{role}_options") != options[role]:
            errors.append(f"capture plan {role} ASAN_OPTIONS are inconsistent")
        if not _same_path(detector.get(f"{role}_exit_marker"), markers[role]):
            errors.append(f"capture plan {role} exit-marker path is inconsistent")
        if not _same_path(artifact_paths.get(f"{role}_asan_exit_marker"), markers[role]):
            errors.append(f"capture plan artifact map does not bind the {role} exit marker")

    launch_keys = {
        "schema_version", "status", "mode", "utc_unix_ms", "host_pid", "client_pid",
        "detector_contract", "asan_runtime_path", "host_asan_runtime_loaded",
        "client_asan_runtime_loaded", "host_asan_exit_marker", "client_asan_exit_marker",
        "host_asan_log_prefix", "client_asan_log_prefix", "host_asan_options",
        "client_asan_options", "host_process_image", "client_process_image",
        "process_exit_monitor",
    }
    if set(launch) != launch_keys:
        errors.append("launch manifest native-detector field set is inexact")
    if (launch.get("schema_version") != "2" or launch.get("status") != "launched" or
            launch.get("mode") != "emulator_proxy_dual_direct" or
            launch.get("detector_contract") != ASAN_DETECTOR_CONTRACT or
            launch.get("process_exit_monitor") != "launcher_retained_process_handles"):
        errors.append("launch manifest native-detector contract/status is invalid")
    if _canonical_ini_decimal(launch.get("utc_unix_ms"), 1, 0x7FFFFFFFFFFFFFFF) is None:
        errors.append("launch manifest UTC timestamp is invalid")
    if not _same_path(launch.get("asan_runtime_path"), runtime_path):
        errors.append("launch manifest ASan runtime path differs from the pinned path")
    for role in ("host", "client"):
        expected_pid = role_pids.get(role)
        manifest_pid = _canonical_ini_decimal(
            launch.get(f"{role}_pid"), 1, MAX_WINDOWS_PID)
        if expected_pid is None or manifest_pid != expected_pid:
            errors.append(f"launch manifest {role} PID differs from the trace PID")
        if launch.get(f"{role}_asan_runtime_loaded") != "1":
            errors.append(f"launch manifest does not prove the {role} ASan runtime load")
        if not _same_path(launch.get(f"{role}_asan_exit_marker"), markers[role]):
            errors.append(f"launch manifest {role} exit-marker path is invalid")
        if not _same_path(launch.get(f"{role}_asan_log_prefix"), prefixes[role]):
            errors.append(f"launch manifest {role} ASan log prefix is invalid")
        if launch.get(f"{role}_asan_options") != options[role]:
            errors.append(f"launch manifest {role} ASAN_OPTIONS are invalid")
        if not _same_path(launch.get(f"{role}_process_image"), game_exe):
            errors.append(f"launch manifest {role} process image is not the exact game EXE")

    if (state.get("schema_version") != 2 or state.get("status") != "finalized" or
            not _fixed_pins_match(state.get("expected_sha256"), 2)):
        errors.append("controller state is not finalized under the schema-v2 detector pins")
    if state.get("preexisting_asan_runtime") != plan.get("preexisting_asan_runtime"):
        errors.append("controller state and capture plan ASan runtime baselines disagree")
    bindings = state.get("bindings")
    if (not isinstance(bindings, dict) or
            bindings.get("launcher") != EXPECTED_CONTROLLER_SHA256["launcher"]):
        errors.append("controller state does not bind the pinned detector launcher")

    launcher_path = root / "launch" / "ror2_instance_launcher.exe"
    try:
        if _is_reparse_or_symlink(launcher_path):
            raise EvidenceError("detector launcher must not be a symlink or reparse point")
        launcher_bytes = _read_stable_bytes(
            launcher_path, "detector launcher", maximum=16 * 1024 * 1024)
        launcher_sha = hashlib.sha256(launcher_bytes).hexdigest().upper()
        if (len(launcher_bytes) != EXPECTED_LAUNCHER_BYTE_COUNT or
                launcher_sha != EXPECTED_CONTROLLER_SHA256["launcher"]):
            errors.append("staged detector launcher does not match its exact pinned binary")
        inputs["launcher"] = {
            "path": str(launcher_path),
            "relative_path": "launch/ror2_instance_launcher.exe",
            "byte_count": len(launcher_bytes),
            "sha256": launcher_sha,
            "stable_during_read": True,
        }
    except EvidenceError as error:
        errors.append(str(error))

    marker_keys = {
        "schema_version", "status", "role", "pid", "exit_code", "utc_unix_ms",
        "detector_contract", "process_exit_observed",
        "process_handle_retained_until_exit", "asan_runtime_path", "asan_log_prefix",
        "asan_log_file", "asan_log_path", "asan_log_size_bytes",
        "asan_init_marker_count", "asan_finding_marker_count", "asan_options",
    }
    for role in ("host", "client"):
        expected_pid = role_pids.get(role)
        role_result: dict[str, Any] = {
            "pid": expected_pid,
            "marker": str(markers[role]),
            "log_prefix": str(prefixes[role]),
            "status": STATUS_FAILED,
        }
        result["roles"][role] = role_result
        if expected_pid is None:
            errors.append(f"{role} trace PID is unavailable for native detector binding")
            continue
        detector_dir = prefixes[role].parent
        log_path = pathlib.Path(str(prefixes[role]) + f".{expected_pid}")
        expected_names = {"process-exit.ini", f"asan.{expected_pid}"}
        try:
            if (_is_reparse_or_symlink(detector_dir) or not detector_dir.is_dir()):
                raise EvidenceError(f"{role} detector directory is missing or a reparse point")
            observed_names = {candidate.name for candidate in detector_dir.iterdir()}
            if observed_names != expected_names:
                raise EvidenceError(
                    f"{role} detector directory does not contain exactly the marker and PID log")
            for candidate in (markers[role], log_path):
                if (_is_reparse_or_symlink(candidate) or not candidate.is_file()):
                    raise EvidenceError(
                        f"{role} detector evidence is not a direct regular file: {candidate.name}")
            marker_bytes = _read_stable_bytes(
                markers[role], f"{role} ASan exit marker", maximum=1024 * 1024)
            marker = _parse_simple_ini(marker_bytes, markers[role])
            log_bytes = _read_stable_bytes(
                log_path, f"{role} native ASan log", maximum=MAX_ASAN_LOG_BYTES)
        except (EvidenceError, OSError) as error:
            errors.append(str(error))
            continue

        marker_pid = _canonical_ini_decimal(marker.get("pid"), 1, MAX_WINDOWS_PID)
        marker_exit = _canonical_ini_decimal(marker.get("exit_code"), 0, MAX_WINDOWS_PID)
        marker_size = _canonical_ini_decimal(
            marker.get("asan_log_size_bytes"), 1, MAX_ASAN_LOG_BYTES)
        marker_init = _canonical_ini_decimal(marker.get("asan_init_marker_count"), 0, 2**31)
        marker_findings = _canonical_ini_decimal(
            marker.get("asan_finding_marker_count"), 0, 2**31)
        if set(marker) != marker_keys:
            errors.append(f"{role} ASan exit marker has an inexact field set")
        if (marker.get("schema_version") != "2" or marker.get("status") != "clean_exit" or
                marker.get("role") != role or marker_pid != expected_pid or marker_exit != 0 or
                marker.get("detector_contract") != ASAN_DETECTOR_CONTRACT or
                marker.get("process_exit_observed") != "1" or
                marker.get("process_handle_retained_until_exit") != "1"):
            errors.append(f"{role} ASan exit marker does not prove a retained-handle clean exit")
        if _canonical_ini_decimal(marker.get("utc_unix_ms"), 1, 0x7FFFFFFFFFFFFFFF) is None:
            errors.append(f"{role} ASan exit marker UTC timestamp is invalid")
        if (not _same_path(marker.get("asan_runtime_path"), runtime_path) or
                not _same_path(marker.get("asan_log_prefix"), prefixes[role]) or
                marker.get("asan_log_file") != f"asan.{expected_pid}" or
                not _same_path(marker.get("asan_log_path"), log_path) or
                marker.get("asan_options") != options[role]):
            errors.append(f"{role} ASan exit marker path/options binding is invalid")

        init_count = log_bytes.count(ASAN_INITIALIZATION_MARKER)
        finding_counts = {
            marker.decode("ascii"): log_bytes.count(marker)
            for marker in ASAN_FINDING_MARKERS
        }
        finding_count = sum(finding_counts.values())
        if (not log_bytes or len(log_bytes) > MAX_ASAN_LOG_BYTES or
                marker_size != len(log_bytes)):
            errors.append(f"{role} native ASan log size does not match its bounded marker")
        if marker_init != 1 or init_count != 1:
            errors.append(f"{role} native ASan log does not contain exactly one initialization")
        if marker_findings != 0 or finding_count != 0:
            errors.append(f"{role} native ASan log contains a sanitizer finding")

        log_sha = hashlib.sha256(log_bytes).hexdigest().upper()
        marker_sha = hashlib.sha256(marker_bytes).hexdigest().upper()
        inputs[f"{role}_asan_exit_marker"] = {
            "path": str(markers[role]),
            "relative_path": f"{role}/detector/process-exit.ini",
            "byte_count": len(marker_bytes),
            "sha256": marker_sha,
            "stable_during_read": True,
        }
        inputs[f"{role}_asan_log"] = {
            "path": str(log_path),
            "relative_path": f"{role}/detector/asan.{expected_pid}",
            "byte_count": len(log_bytes),
            "sha256": log_sha,
            "stable_during_read": True,
        }
        role_result.update({
            "native_log": str(log_path),
            "native_log_byte_count": len(log_bytes),
            "native_log_sha256": log_sha,
            "initialization_marker_count": init_count,
            "finding_marker_count": finding_count,
            "finding_markers": finding_counts,
            "exit_code": marker_exit,
            "status": STATUS_PASSED if not any(
                message.startswith(f"{role} ") for message in errors) else STATUS_FAILED,
        })

    if final_path.is_file():
        try:
            final_manifest = _read_json(final_path, "final manifest")
            baseline = plan.get("preexisting_asan_runtime")
            recovery = artifact_paths.get("recovery_asan_runtime")
            baseline_present = isinstance(baseline, dict) and baseline.get("present") is True
            expected_final_contract = {
                "claim_scope": (
                    "Detector provenance and files only; ASan initialization, findings, clean "
                    "termination, and UAF status require semantic validation."),
                "instrumented_emulator_sha256": EXPECTED_CONTROLLER_SHA256["emulator"],
                "runtime": {
                    "basename": ASAN_RUNTIME_BASENAME,
                    "deployed_path": str(runtime_path),
                    "sha256": EXPECTED_CONTROLLER_SHA256["asan_runtime"],
                    "preexisting_baseline": baseline,
                    "baseline_recovery_path": recovery if baseline_present else None,
                },
                "launcher_attestation": {
                    "detector_contract": ASAN_DETECTOR_CONTRACT,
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
                        "log_prefix": str(prefixes[role]),
                        "options": options[role],
                        "native_log_name": "asan.<launcher_pid>",
                        "native_log_max_bytes": MAX_ASAN_LOG_BYTES,
                        "exit_marker": str(markers[role]),
                    }
                    for role in ("host", "client")
                },
            }
            if (final_manifest.get("schema_version") != 2 or
                    not _fixed_pins_match(final_manifest.get("expected_sha256"), 2) or
                    final_manifest.get("asan_detector_contract") != expected_final_contract):
                errors.append("final manifest does not bind the exact native ASan contract")
        except EvidenceError as error:
            errors.append(str(error))
    elif control_binding.get("controller_status") == "finalized":
        errors.append("finalized native detector capture is missing its final manifest")

    if errors:
        result["status"] = STATUS_FAILED
        result["reason"] = "native ASan evidence is missing, malformed, mismatched, or reports a finding"
    elif not result["full_selected_ten_cycle_interval"]:
        result["reason"] = "native ASan evidence lacks a complete selected ten-cycle interval"
    elif trace_shutdown == STATUS_FAILED:
        result["status"] = STATUS_FAILED
        result["reason"] = "native ASan evidence contradicts normal proxy/emulator shutdown"
    elif trace_shutdown != STATUS_PASSED:
        result["reason"] = "native ASan evidence lacks normal proxy/emulator shutdown"
    else:
        result["status"] = STATUS_PASSED
        result["reason"] = (
            "both PID-bound native ASan logs initialized exactly once, contain no finding, and "
            "the retained process handles observed clean exit after the full selected interval")
    return result


def _release_process_exit_evidence(
        root: pathlib.Path, paths: dict[str, pathlib.Path],
        role_pids: dict[str, Optional[int]], trace_shutdown: str,
        control_binding: dict[str, Any], inputs: dict[str, dict[str, Any]]) -> dict[str, Any]:
    """Validate schema-v3 launcher-owned process exits without implying ASan coverage."""
    result: dict[str, Any] = {
        "contract": "release_retained_process_exit_v1",
        "status": STATUS_UNPROVEN,
        "reason": "not a Release-profile capture",
        "errors": [],
        "roles": {},
        "live_game_emulator_instrumented": False,
        "asan_runtime_deployed": False,
        "asan_options_injected": False,
        "normal_proxy_and_emulator_shutdown": trace_shutdown,
    }
    if control_binding.get("execution_profile") != RELEASE_EXECUTION_PROFILE:
        return result
    if control_binding.get("status") != STATUS_PASSED:
        result["status"] = (
            STATUS_FAILED if control_binding.get("status") == STATUS_FAILED
            else STATUS_UNPROVEN)
        result["reason"] = "the Release controller binding is invalid or incomplete"
        if result["status"] == STATUS_FAILED:
            result["errors"].append(
                "Release process-exit evidence requires a valid controller binding")
        return result
    if control_binding.get("controller_pin_revision") != "current_schema_v3_release":
        result["status"] = STATUS_FAILED
        result["reason"] = "the Release capture does not use the current fixed pins"
        result["errors"].append("Release process-exit evidence uses unexpected pins")
        return result
    if control_binding.get("controller_status") != "finalized":
        result["reason"] = (
            "Release process-exit evidence is not promoted until the controller and final "
            "manifest are finalized")
        return result

    try:
        plan = _read_json(paths["capture_plan"], "capture plan")
        launch = _parse_simple_ini(
            _read_stable_bytes(paths["launch_manifest"], "launch manifest"),
            paths["launch_manifest"])
        state = _read_json(paths["controller_state"], "controller state")
        final_path = root / "audit" / "final-manifest.json"
        final_manifest = _read_json(final_path, "final manifest")
    except EvidenceError as error:
        result["status"] = STATUS_FAILED
        result["reason"] = "Release process-exit control files are malformed"
        result["errors"].append(str(error))
        return result

    errors: list[str] = result["errors"]
    game_paths = plan.get("game_paths")
    artifact_paths = plan.get("artifact_paths")
    if not isinstance(game_paths, dict) or not isinstance(artifact_paths, dict):
        errors.append("Release capture plan lacks game/artifact path maps")
        game_paths = {}
        artifact_paths = {}
    game_exe_value = game_paths.get("game_exe")
    renamed_emulator_value = game_paths.get("renamed_emulator")
    if not isinstance(game_exe_value, str) or not pathlib.Path(game_exe_value).is_absolute():
        errors.append("Release capture plan game executable path is not absolute")
        game_exe = pathlib.Path()
    else:
        game_exe = pathlib.Path(game_exe_value)
    if (not isinstance(renamed_emulator_value, str) or
            not pathlib.Path(renamed_emulator_value).is_absolute()):
        errors.append("Release capture plan emulator deployment path is not absolute")
        renamed_emulator = pathlib.Path()
    else:
        renamed_emulator = pathlib.Path(renamed_emulator_value)

    launcher_path = root / "launch" / "ror2_instance_launcher.exe"
    try:
        if _is_reparse_or_symlink(launcher_path):
            raise EvidenceError("Release launcher must not be a symlink or reparse point")
        launcher_bytes = _read_stable_bytes(
            launcher_path, "Release launcher", maximum=16 * 1024 * 1024)
        launcher_sha = hashlib.sha256(launcher_bytes).hexdigest().upper()
        if (len(launcher_bytes) != EXPECTED_LAUNCHER_BYTE_COUNT or
                launcher_sha != EXPECTED_RELEASE_CONTROLLER_SHA256["launcher"]):
            errors.append("staged Release launcher does not match its fixed binary")
        inputs["launcher"] = {
            "path": str(launcher_path),
            "relative_path": "launch/ror2_instance_launcher.exe",
            "byte_count": len(launcher_bytes),
            "sha256": launcher_sha,
            "stable_during_read": True,
        }
    except EvidenceError as error:
        errors.append(str(error))

    expected_launch_values = {
        "schema_version": "3",
        "status": "launched",
        "mode": RELEASE_LAUNCHER_MODE,
        "execution_profile": RELEASE_EXECUTION_PROFILE,
        "detector_contract": RELEASE_DETECTOR_CONTRACT,
        "memory_safety_contract": RELEASE_MEMORY_SAFETY_CONTRACT,
        "asan_runtime_required": "0",
        "asan_options_injected": "0",
        "host_asan_dynamic_runtime_loaded": "0",
        "client_asan_dynamic_runtime_loaded": "0",
        "process_exit_monitor": "launcher_retained_process_handles",
    }
    for key, expected in expected_launch_values.items():
        if launch.get(key) != expected:
            errors.append(f"Release launch manifest field {key} is invalid")
    if state.get("status") != "finalized":
        errors.append("Release controller state is not finalized")
    if (state.get("expected_sha256") != EXPECTED_RELEASE_CONTROLLER_SHA256 or
            plan.get("expected_sha256") != EXPECTED_RELEASE_CONTROLLER_SHA256):
        errors.append("Release plan/state do not carry the fixed profile-aware pins")

    marker_keys = {
        "schema_version", "status", "role", "pid", "exit_code", "utc_unix_ms",
        "execution_profile", "detector_contract", "memory_safety_contract",
        "process_exit_observed", "process_handle_retained_until_exit",
        "process_image_verified_at_launch", "asan_dynamic_runtime_loaded",
        "asan_options_injected", "process_image",
    }
    for role in ("host", "client"):
        expected_pid = role_pids.get(role)
        marker_path = root / role / "detector" / "process-exit.ini"
        role_result: dict[str, Any] = {
            "pid": expected_pid, "marker": str(marker_path), "status": STATUS_FAILED,
        }
        result["roles"][role] = role_result
        if expected_pid is None:
            errors.append(f"{role} trace PID is unavailable for Release exit binding")
            continue
        try:
            detector_dir = marker_path.parent
            if (_is_reparse_or_symlink(detector_dir) or not detector_dir.is_dir()):
                raise EvidenceError(
                    f"{role} Release detector directory is missing or a reparse point")
            observed_names = {candidate.name for candidate in detector_dir.iterdir()}
            if observed_names != {"process-exit.ini"}:
                raise EvidenceError(
                    f"{role} Release detector directory must contain only process-exit.ini")
            if _is_reparse_or_symlink(marker_path):
                raise EvidenceError(f"{role} Release exit marker is unsafe")
            marker_bytes = _read_stable_bytes(
                marker_path, f"{role} Release exit marker", maximum=1024 * 1024)
            marker = _parse_simple_ini(marker_bytes, marker_path)
        except (EvidenceError, OSError) as error:
            errors.append(str(error))
            continue
        marker_pid = _canonical_ini_decimal(marker.get("pid"), 1, MAX_WINDOWS_PID)
        marker_exit = _canonical_ini_decimal(marker.get("exit_code"), 0, MAX_WINDOWS_PID)
        if set(marker) != marker_keys:
            errors.append(f"{role} Release exit marker has an inexact field set")
        expected_marker_values = {
            "schema_version": "3", "status": "zero_exit", "role": role,
            "execution_profile": RELEASE_EXECUTION_PROFILE,
            "detector_contract": RELEASE_DETECTOR_CONTRACT,
            "memory_safety_contract": RELEASE_MEMORY_SAFETY_CONTRACT,
            "process_exit_observed": "1",
            "process_handle_retained_until_exit": "1",
            "process_image_verified_at_launch": "1",
            "asan_dynamic_runtime_loaded": "0", "asan_options_injected": "0",
        }
        if any(marker.get(key) != value for key, value in expected_marker_values.items()):
            errors.append(f"{role} Release exit marker contract is invalid")
        if marker_pid != expected_pid or marker_exit != 0:
            errors.append(f"{role} Release exit marker does not prove a zero exit")
        if _canonical_ini_decimal(
                marker.get("utc_unix_ms"), 1, 0x7FFFFFFFFFFFFFFF) is None:
            errors.append(f"{role} Release exit marker UTC timestamp is invalid")
        if (not _same_path(marker.get("process_image"), game_exe) or
                not _same_path(launch.get(f"{role}_process_image"), game_exe) or
                not _same_path(launch.get(f"{role}_process_exit_marker"), marker_path) or
                not _same_path(artifact_paths.get(f"{role}_process_exit_marker"), marker_path)):
            errors.append(f"{role} Release process image/marker path binding is invalid")
        marker_sha = hashlib.sha256(marker_bytes).hexdigest().upper()
        inputs[f"{role}_process_exit_marker"] = {
            "path": str(marker_path),
            "relative_path": f"{role}/detector/process-exit.ini",
            "byte_count": len(marker_bytes),
            "sha256": marker_sha,
            "stable_during_read": True,
        }
        role_result.update({
            "exit_code": marker_exit,
            "marker_sha256": marker_sha,
            "asan_dynamic_runtime_loaded": False,
            "asan_options_injected": False,
            "status": STATUS_PASSED if not any(
                message.startswith(f"{role} ") for message in errors) else STATUS_FAILED,
        })

    baseline = plan.get("preexisting_asan_runtime")
    if state.get("preexisting_asan_runtime") != baseline:
        errors.append("Release plan/state pre-existing ASan runtime baselines disagree")
    expected_memory_contract = {
        "execution_profile": RELEASE_EXECUTION_PROFILE,
        "detector_contract": RELEASE_DETECTOR_CONTRACT,
        "memory_safety_contract": RELEASE_MEMORY_SAFETY_CONTRACT,
        "live_game_emulator_instrumented": False,
        "asan_runtime_deployed": False,
        "asan_options_injected": False,
        "preexisting_asan_runtime_unchanged": baseline,
        "release_emulator": {
            "deployed_path": str(renamed_emulator),
            "sha256": EXPECTED_RELEASE_CONTROLLER_SHA256["emulator"],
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
                "exit_marker": str(root / role / "detector" / "process-exit.ini"),
                "process_image": str(game_exe),
            }
            for role in ("host", "client")
        },
        "external_sampling_boundary": (
            "Working-set/private-bytes/handle sampling and its semantic bounds are "
            "validated outside this controller artifact root; this controller makes no "
            "resource-bound pass claim."),
    }
    if (final_manifest.get("schema_version") != 2 or
            final_manifest.get("execution_profile") != RELEASE_EXECUTION_PROFILE or
            final_manifest.get("expected_sha256") != EXPECTED_RELEASE_CONTROLLER_SHA256 or
            final_manifest.get("detector_contract") != RELEASE_DETECTOR_CONTRACT or
            "asan_detector_contract" in final_manifest or
            final_manifest.get("memory_safety_contract") != expected_memory_contract):
        errors.append("final manifest does not bind the exact Release memory-safety contract")

    if errors:
        result["status"] = STATUS_FAILED
        result["reason"] = (
            "Release process-exit evidence is missing, malformed, or contradicts its "
            "explicitly uninstrumented contract")
    elif trace_shutdown == STATUS_FAILED:
        result["status"] = STATUS_FAILED
        result["reason"] = "Release exits contradict normal proxy/emulator shutdown"
    elif trace_shutdown != STATUS_PASSED:
        result["reason"] = "Release exits lack normal proxy/emulator shutdown"
    else:
        result["status"] = STATUS_PASSED
        result["reason"] = (
            "both launcher-retained process handles observed zero exits with explicit zero "
            "ASan injection/load attestations; no live detector claim is made")
    return result


def _external_safety_file(
        base: pathlib.Path, value: Any, description: str,
        claimed_sha256: Any, maximum: int = MAX_JSON_DOCUMENT_BYTES
        ) -> tuple[pathlib.Path, bytes, dict[str, Any]]:
    if not isinstance(value, str) or not value:
        raise EvidenceError(f"{description} path must be a non-empty string")
    if (not isinstance(claimed_sha256, str) or
            not re.fullmatch(r"[0-9A-F]{64}", claimed_sha256)):
        raise EvidenceError(f"{description} SHA-256 must be canonical uppercase hex")
    try:
        candidate = pathlib.Path(value)
        path = (candidate if candidate.is_absolute() else base / candidate).resolve()
    except (OSError, ValueError) as error:
        raise EvidenceError(f"could not resolve {description}: {error}") from error
    if _is_reparse_or_symlink(path):
        raise EvidenceError(f"{description} must be a direct regular file: {path}")
    content = _read_stable_bytes(path, description, maximum=maximum)
    actual_sha = hashlib.sha256(content).hexdigest().upper()
    if actual_sha != claimed_sha256:
        raise EvidenceError(f"{description} hash mismatch")
    return path, content, {
        "path": str(path), "byte_count": len(content), "sha256": actual_sha,
        "stable_during_read": True,
    }


def _external_safety_check(
        path: Optional[pathlib.Path], resource_path: Optional[pathlib.Path],
        resources: dict[str, Any], control_binding: dict[str, Any]) -> dict[str, Any]:
    result: dict[str, Any] = {
        "contract": EXTERNAL_SAFETY_CONTRACT,
        "present": bool(path and path.is_file()),
        "status": STATUS_UNPROVEN,
        "reason": "external safety evidence was not supplied",
        "errors": [],
        "subclaims": {
            "live_release_resource_pairing": STATUS_UNPROVEN,
            "same_process_forty_cycle_asan_harness": STATUS_UNPROVEN,
            "deliberate_heap_uaf_canary": STATUS_UNPROVEN,
        },
        "observations": {},
        "input_files": {},
    }
    if path is None:
        return result
    external_path = path.resolve()
    try:
        if _is_reparse_or_symlink(external_path):
            raise EvidenceError(
                f"external safety manifest must be a direct regular file: {external_path}")
        external_bytes = _read_stable_bytes(
            external_path, "external safety manifest")
        document = _json_object(
            external_bytes, external_path, "external safety manifest")
    except EvidenceError as error:
        result["status"] = STATUS_FAILED
        result["reason"] = "external safety manifest is missing, unsafe, or malformed"
        result["errors"].append(str(error))
        return result
    result["present"] = True
    result["input_files"]["external_safety_manifest"] = {
        "path": str(external_path), "byte_count": len(external_bytes),
        "sha256": hashlib.sha256(external_bytes).hexdigest().upper(),
        "stable_during_read": True,
    }
    expected_top_keys = {
        "artifact_kind", "schema_version", "contract", "live_release",
        "asan_harness", "uaf_canary",
    }
    if set(document) != expected_top_keys:
        result["errors"].append("external safety manifest has an inexact field set")
    if (document.get("artifact_kind") != "ror2_m6_external_safety_evidence" or
            document.get("schema_version") != 1 or
            document.get("contract") != EXTERNAL_SAFETY_CONTRACT):
        result["errors"].append("external safety manifest kind/schema/contract is invalid")
    if control_binding.get("execution_profile") != RELEASE_EXECUTION_PROFILE:
        result["errors"].append(
            "external Release safety evidence was supplied for a non-Release capture")
    if control_binding.get("status") != STATUS_PASSED:
        result["errors"].append(
            "external safety evidence requires a passing live Release controller binding")

    base = external_path.parent
    live = document.get("live_release")
    live_keys = {
        "execution_profile", "live_game_emulator_instrumented",
        "asan_runtime_deployed", "asan_options_injected",
        "resource_evidence_file", "resource_evidence_sha256",
        "required_resource_sample_points_per_role",
    }
    if not isinstance(live, dict) or set(live) != live_keys:
        result["errors"].append("external live_release object has an inexact field set")
        live = {}
    expected_live = {
        "execution_profile": RELEASE_EXECUTION_PROFILE,
        "live_game_emulator_instrumented": False,
        "asan_runtime_deployed": False,
        "asan_options_injected": False,
        "required_resource_sample_points_per_role": REQUIRED_CYCLES + 1,
    }
    if any(live.get(key) != value for key, value in expected_live.items()):
        result["errors"].append(
            "external live_release object does not explicitly document uninstrumented live use")
    try:
        resource_bound_path, _, resource_metadata = _external_safety_file(
            base, live.get("resource_evidence_file"), "bound live resource evidence",
            live.get("resource_evidence_sha256"))
        result["input_files"]["live_resource_evidence"] = resource_metadata
        if resource_path is None or resource_bound_path != resource_path.resolve():
            result["errors"].append(
                "external safety manifest is not paired with --resource-evidence")
        elif (resources.get("errors") or
              resources.get("subclaims", {}).get("bounded_resource_samples") != STATUS_PASSED):
            result["errors"].append(
                "paired live resource evidence does not prove the eleven-point bounds")
        else:
            result["subclaims"]["live_release_resource_pairing"] = STATUS_PASSED
            result["observations"]["live_release"] = {
                "execution_profile": RELEASE_EXECUTION_PROFILE,
                "live_game_emulator_instrumented": False,
                "asan_runtime_deployed": False,
                "asan_options_injected": False,
                "resource_evidence": resource_metadata,
                "sample_points_per_role": REQUIRED_CYCLES + 1,
            }
    except EvidenceError as error:
        result["errors"].append(str(error))

    harness = document.get("asan_harness")
    harness_keys = {
        "manifest_file", "manifest_sha256", "instrumented_emulator_file",
        "instrumented_emulator_sha256", "asan_runtime_file", "asan_runtime_sha256",
        "uninstrumented_lobby_node_file", "uninstrumented_lobby_node_sha256",
        "pid_logs",
    }
    if not isinstance(harness, dict) or set(harness) != harness_keys:
        result["errors"].append("external asan_harness object has an inexact field set")
        harness = {}
    harness_errors: list[str] = []
    emulator_bytes = b""
    runtime_bytes = b""
    node_bytes = b""
    try:
        harness_path, harness_bytes, harness_metadata = _external_safety_file(
            base, harness.get("manifest_file"), "40-cycle harness manifest",
            harness.get("manifest_sha256"))
        emulator_path, emulator_bytes, emulator_metadata = _external_safety_file(
            base, harness.get("instrumented_emulator_file"),
            "instrumented harness emulator", harness.get("instrumented_emulator_sha256"),
            maximum=64 * 1024 * 1024)
        runtime_path, runtime_bytes, runtime_metadata = _external_safety_file(
            base, harness.get("asan_runtime_file"), "harness ASan runtime",
            harness.get("asan_runtime_sha256"), maximum=64 * 1024 * 1024)
        node_path, node_bytes, node_metadata = _external_safety_file(
            base, harness.get("uninstrumented_lobby_node_file"),
            "uninstrumented harness lobby node",
            harness.get("uninstrumented_lobby_node_sha256"), maximum=64 * 1024 * 1024)
        if (emulator_metadata["sha256"] != EXPECTED_CONTROLLER_SHA256["emulator"] or
                harness.get("instrumented_emulator_sha256") !=
                EXPECTED_CONTROLLER_SHA256["emulator"]):
            harness_errors.append("harness emulator does not match the fixed ASan build")
        if (runtime_metadata["sha256"] != EXPECTED_CONTROLLER_SHA256["asan_runtime"] or
                harness.get("asan_runtime_sha256") !=
                EXPECTED_CONTROLLER_SHA256["asan_runtime"]):
            harness_errors.append("harness runtime does not match the fixed ASan runtime")
        if (node_metadata["sha256"] != EXPECTED_UNINSTRUMENTED_LOBBY_NODE_SHA256 or
                harness.get("uninstrumented_lobby_node_sha256") !=
                EXPECTED_UNINSTRUMENTED_LOBBY_NODE_SHA256):
            harness_errors.append(
                "harness lobby node does not match the fixed uninstrumented executable")
        harness_manifest = _json_object(
            harness_bytes, harness_path, "40-cycle harness manifest")
        result["input_files"].update({
            "harness_manifest": harness_metadata,
            "harness_instrumented_emulator": emulator_metadata,
            "harness_asan_runtime": runtime_metadata,
            "harness_uninstrumented_lobby_node": node_metadata,
        })
    except EvidenceError as error:
        harness_errors.append(str(error))
        harness_manifest = {}

    expected_harness_keys = {
        "artifact_directory", "artifact_errors", "completed_cycles", "completed_utc",
        "cycles", "identities", "input_binaries", "memory_plateau", "mode",
        "oracle_provenance", "process_memory", "processes", "requested_cycles",
        "roles", "schema_version", "started_utc", "status", "suite_id",
    }
    if harness_manifest and set(harness_manifest) != expected_harness_keys:
        harness_errors.append("40-cycle harness manifest has an inexact field set")
    cycles = harness_manifest.get("cycles")
    if (harness_manifest.get("schema_version") != 1 or
            harness_manifest.get("status") != STATUS_PASSED or
            harness_manifest.get("mode") != "same_process_multi_cycle" or
            harness_manifest.get("requested_cycles") != 40 or
            harness_manifest.get("completed_cycles") != 40 or
            harness_manifest.get("artifact_errors") != [] or
            not isinstance(cycles, list) or len(cycles) != 40):
        harness_errors.append("harness manifest does not independently prove 40/40 passed")
        cycles = []
    cycle_end: dict[str, list[int]] = {"host": [], "client": []}
    observed_lobby_ids: set[str] = set()
    observed_run_ids: set[str] = set()
    cycle_keys = {
        "callback_notification_counts", "copy_details_result_code", "cycle",
        "lobby_absent_after_teardown", "lobby_id", "process_memory", "run_id", "status",
    }
    for expected_cycle, cycle in enumerate(cycles, 1):
        if (not isinstance(cycle, dict) or set(cycle) != cycle_keys or
                cycle.get("cycle") != expected_cycle or cycle.get("status") != STATUS_PASSED):
            harness_errors.append(f"harness cycle {expected_cycle} is malformed or not passed")
            continue
        lobby_id = cycle.get("lobby_id")
        run_id = cycle.get("run_id")
        if (not isinstance(lobby_id, str) or not lobby_id or lobby_id in observed_lobby_ids or
                not isinstance(run_id, str) or not run_id or run_id in observed_run_ids or
                cycle.get("copy_details_result_code") != 18 or
                cycle.get("lobby_absent_after_teardown") != {
                    "host": True, "client": True} or
                cycle.get("callback_notification_counts") != {"host": 10, "client": 7}):
            harness_errors.append(
                f"harness cycle {expected_cycle} does not prove its complete passed outcome")
        else:
            observed_lobby_ids.add(lobby_id)
            observed_run_ids.add(run_id)
        process_memory = cycle.get("process_memory")
        role_memory = process_memory.get("roles") if isinstance(process_memory, dict) else None
        for role in ("host", "client"):
            sample = role_memory.get(role) if isinstance(role_memory, dict) else None
            required_numeric = (
                "start_resident_bytes", "end_resident_bytes", "peak_observed_resident_bytes",
                "lifetime_os_peak_resident_bytes_at_end", "cap_bytes", "sample_count",
                "sample_interval_ms", "duration_ms",
            )
            resident_keys = (
                "start_resident_bytes", "end_resident_bytes",
                "peak_observed_resident_bytes", "lifetime_os_peak_resident_bytes_at_end",
            )
            if (not isinstance(sample, dict) or sample.get("cycle") != expected_cycle or
                    sample.get("metric") != "working_set_bytes" or
                    sample.get("cap_exceeded") is not False or
                    any(not isinstance(sample.get(key), int) or
                        isinstance(sample.get(key), bool) or sample.get(key) < 0
                        for key in required_numeric) or
                    sample.get("cap_bytes", 0) <= 0 or sample.get("sample_count", 0) <= 0 or
                    sample.get("sample_interval_ms", 0) <= 0 or
                    sample.get("duration_ms", 0) <= 0 or
                    sample["start_resident_bytes"] >
                    sample["peak_observed_resident_bytes"] or
                    sample["end_resident_bytes"] >
                    sample["peak_observed_resident_bytes"] or
                    sample["peak_observed_resident_bytes"] >
                    sample["lifetime_os_peak_resident_bytes_at_end"] or
                    any(sample[key] > sample["cap_bytes"] for key in resident_keys)):
                harness_errors.append(
                    f"harness cycle {expected_cycle} {role} memory sample is invalid")
                continue
            cycle_end[role].append(sample["end_resident_bytes"])

    processes = harness_manifest.get("processes")
    pids: dict[str, Optional[int]] = {"host": None, "client": None}
    if not isinstance(processes, dict) or set(processes) != {"host", "client"}:
        harness_errors.append("harness process map is invalid")
    else:
        for role in ("host", "client"):
            process = processes.get(role)
            if (not isinstance(process, dict) or
                    set(process) != {"pid", "same_process_for_all_cycles"} or
                    not isinstance(process.get("pid"), int) or
                    isinstance(process.get("pid"), bool) or
                    not 1 <= process["pid"] <= MAX_WINDOWS_PID or
                    process.get("same_process_for_all_cycles") is not True):
                harness_errors.append(f"harness {role} process identity is invalid")
            else:
                pids[role] = process["pid"]
        if pids["host"] is not None and pids["host"] == pids["client"]:
            harness_errors.append("harness host/client PIDs are not distinct")

    input_binaries = harness_manifest.get("input_binaries")
    expected_binary_records = {
        "eos_dll": ("EOSSDK-Win64-Shipping.dll", emulator_bytes,
                    EXPECTED_CONTROLLER_SHA256["emulator"]),
        "lobby_node": ("lobby_node.exe", node_bytes,
                       EXPECTED_UNINSTRUMENTED_LOBBY_NODE_SHA256),
    }
    if not isinstance(input_binaries, dict) or set(input_binaries) != set(expected_binary_records):
        harness_errors.append("harness manifest input-binary map is invalid")
    else:
        for key, (name, content, sha) in expected_binary_records.items():
            record = input_binaries.get(key)
            if (not isinstance(record, dict) or set(record) != {"bytes", "name", "sha256"} or
                    record.get("name") != name or record.get("bytes") != len(content) or
                    not isinstance(record.get("sha256"), str) or
                    record["sha256"].upper() != sha):
                harness_errors.append(f"harness manifest {key} binary binding is invalid")

    plateau = harness_manifest.get("memory_plateau")
    plateau_observation: dict[str, Any] = {}
    if not isinstance(plateau, dict) or set(plateau) != {"host", "client"}:
        harness_errors.append("harness memory plateau map is invalid")
    else:
        plateau_keys = {
            "end_resident_range_bytes", "first_cycle", "last_cycle",
            "maximum_allowed_range_bytes", "maximum_end_resident_bytes",
            "minimum_end_resident_bytes", "net_end_resident_change_bytes",
            "observed_cycles", "warmup_cycles",
        }
        for role in ("host", "client"):
            summary = plateau.get(role)
            observed = cycle_end[role][32:40] if len(cycle_end[role]) == 40 else []
            if len(observed) != 8 or not isinstance(summary, dict) or set(summary) != plateau_keys:
                harness_errors.append(f"harness {role} memory plateau is malformed")
                continue
            minimum = min(observed)
            maximum = max(observed)
            derived = {
                "end_resident_range_bytes": maximum - minimum,
                "first_cycle": 33, "last_cycle": 40,
                "maximum_allowed_range_bytes": 16 * 1024 * 1024,
                "maximum_end_resident_bytes": maximum,
                "minimum_end_resident_bytes": minimum,
                "net_end_resident_change_bytes": observed[-1] - observed[0],
                "observed_cycles": 8, "warmup_cycles": 32,
            }
            if summary != derived or derived["end_resident_range_bytes"] > 16 * 1024 * 1024:
                harness_errors.append(
                    f"harness {role} memory plateau does not match the 40 cycle records")
            plateau_observation[role] = derived

    logs = harness.get("pid_logs")
    if not isinstance(logs, dict) or set(logs) != {"host", "client"}:
        harness_errors.append("harness pid_logs object must contain exactly host and client")
        logs = {}
    log_paths: dict[str, pathlib.Path] = {}
    log_observations: dict[str, Any] = {}
    for role in ("host", "client"):
        log = logs.get(role)
        if not isinstance(log, dict) or set(log) != {"pid", "file", "sha256"}:
            harness_errors.append(f"harness {role} PID log binding is malformed")
            continue
        if log.get("pid") != pids.get(role):
            harness_errors.append(f"harness {role} PID log does not match the manifest PID")
        try:
            log_path, log_bytes, log_metadata = _external_safety_file(
                base, log.get("file"), f"harness {role} PID-bound ASan log",
                log.get("sha256"), maximum=MAX_ASAN_LOG_BYTES)
            log_paths[role] = log_path
            result["input_files"][f"harness_{role}_asan_log"] = log_metadata
        except EvidenceError as error:
            harness_errors.append(str(error))
            continue
        expected_pid = pids.get(role)
        if log_path.name != f"asan.{expected_pid}":
            harness_errors.append(f"harness {role} ASan log filename is not PID-bound")
        init_count = log_bytes.count(ASAN_INITIALIZATION_MARKER)
        finding_counts = {
            marker.decode("ascii"): log_bytes.count(marker) for marker in ASAN_FINDING_MARKERS
        }
        finding_count = sum(finding_counts.values())
        if init_count != 1 or finding_count != 0:
            harness_errors.append(
                f"harness {role} ASan log does not prove one init and zero findings")
        log_observations[role] = {
            "pid": expected_pid, "path": str(log_path),
            "initialization_marker_count": init_count,
            "finding_marker_count": finding_count,
            "finding_markers": finding_counts,
        }
    if set(log_paths) == {"host", "client"}:
        if log_paths["host"].parent != log_paths["client"].parent:
            harness_errors.append("harness PID logs do not share one detector directory")
        else:
            try:
                observed_names = {
                    item.name for item in log_paths["host"].parent.iterdir() if item.is_file()
                }
                if observed_names != {log_paths["host"].name, log_paths["client"].name}:
                    harness_errors.append(
                        "harness detector directory does not contain exactly the two PID logs")
            except OSError as error:
                harness_errors.append(f"could not enumerate harness detector directory: {error}")

    result["observations"]["asan_harness"] = {
        "manifest": result["input_files"].get("harness_manifest"),
        "requested_cycles": harness_manifest.get("requested_cycles"),
        "completed_cycles": harness_manifest.get("completed_cycles"),
        "pids": pids, "pid_logs": log_observations,
        "derived_memory_plateau": plateau_observation,
        "instrumented_emulator": result["input_files"].get(
            "harness_instrumented_emulator"),
        "asan_runtime": result["input_files"].get("harness_asan_runtime"),
        "uninstrumented_lobby_node": result["input_files"].get(
            "harness_uninstrumented_lobby_node"),
    }
    if harness_errors:
        result["errors"].extend(f"ASan harness: {error}" for error in harness_errors)
    else:
        result["subclaims"]["same_process_forty_cycle_asan_harness"] = STATUS_PASSED

    canary = document.get("uaf_canary")
    canary_keys = {
        "binary_file", "binary_sha256", "runtime_file", "runtime_sha256",
        "log_file", "log_sha256", "observed_exit_code",
    }
    if not isinstance(canary, dict) or set(canary) != canary_keys:
        result["errors"].append("external uaf_canary object has an inexact field set")
        canary = {}
    canary_errors: list[str] = []
    try:
        canary_binary_path, _, canary_binary_metadata = _external_safety_file(
            base, canary.get("binary_file"), "deliberate UAF canary binary",
            canary.get("binary_sha256"), maximum=16 * 1024 * 1024)
        canary_runtime_path, _, canary_runtime_metadata = _external_safety_file(
            base, canary.get("runtime_file"), "deliberate UAF canary ASan runtime",
            canary.get("runtime_sha256"), maximum=64 * 1024 * 1024)
        canary_log_path, canary_log_bytes, canary_log_metadata = _external_safety_file(
            base, canary.get("log_file"), "deliberate UAF canary log",
            canary.get("log_sha256"), maximum=MAX_ASAN_LOG_BYTES)
        result["input_files"].update({
            "uaf_canary_binary": canary_binary_metadata,
            "uaf_canary_runtime": canary_runtime_metadata,
            "uaf_canary_log": canary_log_metadata,
        })
        if (canary_binary_metadata["sha256"] != EXPECTED_UAF_CANARY_SHA256 or
                canary.get("binary_sha256") != EXPECTED_UAF_CANARY_SHA256):
            canary_errors.append("UAF canary binary does not match its fixed executable")
        if (canary_runtime_metadata["sha256"] !=
                EXPECTED_CONTROLLER_SHA256["asan_runtime"] or
                canary.get("runtime_sha256") != EXPECTED_CONTROLLER_SHA256["asan_runtime"]):
            canary_errors.append("UAF canary runtime does not match the fixed ASan runtime")
    except EvidenceError as error:
        canary_errors.append(str(error))
        canary_log_bytes = b""
        canary_binary_path = pathlib.Path()
        canary_runtime_path = pathlib.Path()
        canary_log_path = pathlib.Path()
    canary_counts = {
        "initialization": canary_log_bytes.count(ASAN_INITIALIZATION_MARKER),
        "error": canary_log_bytes.count(b"ERROR: AddressSanitizer"),
        "summary": canary_log_bytes.count(b"SUMMARY: AddressSanitizer"),
        "aborting": canary_log_bytes.count(b"ABORTING"),
    }
    if canary.get("observed_exit_code") != 3:
        canary_errors.append("UAF canary observed exit code is not exactly 3")
    if canary_counts != {
            "initialization": 1, "error": 1, "summary": 1, "aborting": 1}:
        canary_errors.append("UAF canary log marker counts are not exact")
    if b"heap-use-after-free" not in canary_log_bytes:
        canary_errors.append("UAF canary log does not report heap-use-after-free")
    if b"unrecognized" in canary_log_bytes.lower():
        canary_errors.append("UAF canary log reports an unrecognized detector option")
    result["observations"]["uaf_canary"] = {
        "binary": str(canary_binary_path), "runtime": str(canary_runtime_path),
        "log": str(canary_log_path), "observed_exit_code": canary.get("observed_exit_code"),
        "marker_counts": canary_counts,
        "heap_use_after_free_present": b"heap-use-after-free" in canary_log_bytes,
        "unrecognized_option_warning_present": b"unrecognized" in canary_log_bytes.lower(),
    }
    if canary_errors:
        result["errors"].extend(f"UAF canary: {error}" for error in canary_errors)
    else:
        result["subclaims"]["deliberate_heap_uaf_canary"] = STATUS_PASSED

    result["status"] = _status(result["subclaims"].values())
    if result["errors"]:
        result["status"] = STATUS_FAILED
        result["reason"] = (
            "external safety evidence is malformed, mismatched, or fails an independent check")
    elif result["status"] == STATUS_PASSED:
        result["reason"] = (
            "the uninstrumented live Release run is paired to eleven-point resource sampling; "
            "the same-process 40-cycle ASan harness has one clean PID log per role and a "
            "bounded derived plateau; the pinned canary independently detects heap UAF")
    return result


def _exit_reconciliation_check(
        path: Optional[pathlib.Path], root: pathlib.Path,
        resource_path: Optional[pathlib.Path], run_id: Optional[str],
        role_pids: dict[str, Optional[int]],
        selected: Optional[list[dict[str, Any]]], resources: dict[str, Any],
        control_binding: dict[str, Any], manifest: dict[str, Any],
        release_process_exit: dict[str, Any], trace_shutdown: str,
        observed_deadlock_interval: dict[str, Any],
        proxy_no_errors: str, callback_boundaries_status: str,
        inputs: dict[str, dict[str, Any]]) -> dict[str, Any]:
    """Validate a narrow, immutable amendment to a timed-out Release exit wait.

    The original resource document remains authoritative and must still contain
    the failed wait.  This sidecar can only add a stronger, independently bound
    observation: the finalized launcher retained both exact process handles to
    zero exit within the fixed 3600-second interval anchored at the paired
    cycle-10 resource sample.  It never rewrites or reinterprets the failed
    sampler observation.
    """
    subclaim_names = (
        "original_failed_wait_preserved",
        "finalized_release_control_binding",
        "immutable_file_hash_bindings",
        "exact_process_identity_binding",
        "launcher_retained_bounded_exit",
        "normal_ui_exit_attestation",
        "selected_ten_cycle_tick_progress",
        "all_callback_boundaries",
        "no_proxy_errors_in_closed_streams",
        "normal_proxy_and_emulator_shutdown",
        "bounded_eleven_point_resources",
        "cycle10_to_marker_within_3600_seconds",
    )
    result: dict[str, Any] = {
        "contract": EXIT_RECONCILIATION_CONTRACT,
        "present": bool(path and path.is_file()),
        "path": str(path) if path else None,
        "sha256": None,
        "status": STATUS_UNPROVEN,
        "reason": "exit reconciliation evidence was not supplied",
        "errors": [],
        "subclaims": {name: STATUS_UNPROVEN for name in subclaim_names},
        "observations": {},
        "input_files": {},
    }
    if path is None:
        return result

    checks = {name: False for name in subclaim_names}
    errors: list[str] = result["errors"]
    external_path = path.resolve()
    result["path"] = str(external_path)
    try:
        try:
            external_path.relative_to(root.resolve())
        except ValueError:
            pass
        else:
            raise EvidenceError(
                "exit reconciliation sidecar must remain outside the finalized artifact root")
        if _is_reparse_or_symlink(external_path):
            raise EvidenceError(
                f"exit reconciliation sidecar must be a direct regular file: {external_path}")
        external_bytes = _read_stable_bytes(
            external_path, "exit reconciliation sidecar")
        document = _json_object(
            external_bytes, external_path, "exit reconciliation sidecar")
    except EvidenceError as error:
        result["status"] = STATUS_FAILED
        result["reason"] = "exit reconciliation sidecar is missing, unsafe, or malformed"
        errors.append(str(error))
        result["subclaims"] = {name: STATUS_FAILED for name in subclaim_names}
        return result

    result["present"] = True
    result["sha256"] = hashlib.sha256(external_bytes).hexdigest().upper()
    result["input_files"]["sidecar"] = {
        "path": str(external_path), "byte_count": len(external_bytes),
        "sha256": result["sha256"], "stable_during_read": True,
    }
    expected_top_keys = {
        "artifact_kind", "schema_version", "contract", "run_id",
        "artifact_root",
        "original_resource_evidence", "finalized_capture",
        "original_failed_wait", "operator_attestation", "bounded_exit",
    }
    if set(document) != expected_top_keys:
        errors.append("exit reconciliation sidecar has an inexact field set")
    if (document.get("artifact_kind") != "ror2_m6_exit_reconciliation_evidence" or
            document.get("schema_version") != 1 or
            document.get("contract") != EXIT_RECONCILIATION_CONTRACT):
        errors.append("exit reconciliation sidecar kind/schema/contract is invalid")
    if (not isinstance(document.get("run_id"), str) or
            document.get("run_id") != run_id):
        errors.append("exit reconciliation run_id does not match the paired traces")
    artifact_root_ok = _same_path(document.get("artifact_root"), root)
    if not artifact_root_ok:
        errors.append("exit reconciliation artifact_root does not match this capture")

    base = external_path.parent
    bound_files: dict[str, tuple[pathlib.Path, bytes, dict[str, Any]]] = {}
    bound_path_matches: dict[str, bool] = {}

    def bind_file(record: Any, label: str, expected_path: Optional[pathlib.Path],
                  maximum: int = MAX_JSON_DOCUMENT_BYTES) -> None:
        if not isinstance(record, dict) or set(record) != {"file", "sha256"}:
            errors.append(f"{label} binding must contain exactly file and sha256")
            return
        try:
            bound = _external_safety_file(
                base, record.get("file"), label, record.get("sha256"), maximum=maximum)
        except EvidenceError as error:
            errors.append(str(error))
            return
        bound_files[label] = bound
        result["input_files"][label] = bound[2]
        path_matches = expected_path is not None and bound[0] == expected_path.resolve()
        bound_path_matches[label] = path_matches
        if not path_matches:
            errors.append(f"{label} path does not match its authoritative input")

    resource_binding = document.get("original_resource_evidence")
    bind_file(resource_binding, "original_resource_evidence", resource_path)
    resource_document: dict[str, Any] = {}
    resource_bound = bound_files.get("original_resource_evidence")
    resource_hash_ok = False
    if resource_bound is not None:
        try:
            resource_document = _json_object(
                resource_bound[1], resource_bound[0], "original resource evidence")
        except EvidenceError as error:
            errors.append(str(error))
        resource_hash_ok = resources.get("sha256") == resource_bound[2]["sha256"]
        if not resource_hash_ok:
            errors.append(
                "original resource evidence hash differs from the analyzed resource input")

    finalized = document.get("finalized_capture")
    if not isinstance(finalized, dict) or set(finalized) != {
            "controller_state", "final_manifest", "launch_manifest", "roles"}:
        errors.append("finalized_capture has an inexact field set")
        finalized = {}
    state_path = root / "m6-controller-state.json"
    final_path = root / "audit" / "final-manifest.json"
    launch_path = root / "launch" / "launch-manifest.ini"
    bind_file(finalized.get("controller_state"), "controller_state", state_path)
    bind_file(finalized.get("final_manifest"), "final_manifest", final_path)
    bind_file(finalized.get("launch_manifest"), "launch_manifest", launch_path)
    state_bound = bound_files.get("controller_state")
    final_bound = bound_files.get("final_manifest")
    launch_bound = bound_files.get("launch_manifest")
    controller_input = control_binding.get("controller_state_input")
    state_hash_ok = (
        state_bound is not None and isinstance(controller_input, dict) and
        state_bound[2]["sha256"] == controller_input.get("sha256"))
    if state_bound is not None and not state_hash_ok:
        errors.append("reconciliation controller-state hash differs from control binding")
    final_hash_ok = (
        final_bound is not None and final_bound[2]["sha256"] == manifest.get("sha256"))
    if final_bound is not None and not final_hash_ok:
        errors.append("reconciliation final-manifest hash differs from controller binding")
    launch_input = inputs.get("launch_manifest")
    launch_hash_ok = (
        launch_bound is not None and isinstance(launch_input, dict) and
        launch_bound[2]["sha256"] == launch_input.get("sha256"))
    if launch_bound is not None and not launch_hash_ok:
        errors.append("reconciliation launch-manifest hash differs from controller binding")

    control_ok = (
        control_binding.get("status") == STATUS_PASSED and
        control_binding.get("controller_status") == "finalized" and
        control_binding.get("execution_profile") == RELEASE_EXECUTION_PROFILE and
        control_binding.get("controller_pin_revision") == "current_schema_v3_release" and
        manifest.get("status") == STATUS_PASSED)
    checks["finalized_release_control_binding"] = control_ok
    if not control_ok:
        errors.append(
            "exit reconciliation requires a passing finalized current-schema Release binding")

    failure = document.get("original_failed_wait")
    failure_fields = {
        "status", "scope", "timeout_seconds", "observed_exit_codes",
        "terminations", "resource_updated_utc",
    }
    failure_shape_ok = isinstance(failure, dict) and set(failure) == failure_fields
    if not failure_shape_ok:
        errors.append("original_failed_wait has an inexact field set")
        failure = {}
    watchdog = resource_document.get("deadlock_watchdog")
    resource_roles = resource_document.get("roles")
    resource_updated = resource_document.get("updated_utc")
    timeout = watchdog.get("timeout_seconds") if isinstance(watchdog, dict) else None
    codes = watchdog.get("observed_exit_codes") if isinstance(watchdog, dict) else None
    terminations = {
        role: resource_roles.get(role, {}).get("termination")
        if isinstance(resource_roles, dict) and isinstance(resource_roles.get(role), dict)
        else None
        for role in ("host", "client")
    }
    failed_wait_ok = (
        failure_shape_ok and isinstance(watchdog, dict) and
        set(watchdog) == {"status", "scope", "timeout_seconds", "observed_exit_codes"} and
        watchdog.get("status") == "failed" and
        watchdog.get("scope") == "ten_cycle_sequence" and
        isinstance(timeout, (int, float)) and not isinstance(timeout, bool) and
        math.isfinite(timeout) and 0 < timeout <= EXIT_RECONCILIATION_MAX_SECONDS and
        codes == {"host": None, "client": None} and
        all(terminations[role] == {
            "observed": False, "exit_code": None, "forced": None}
            for role in ("host", "client")) and
        isinstance(resource_updated, str) and _utc_microseconds(resource_updated) is not None and
        failure == {
            "status": "failed", "scope": "ten_cycle_sequence",
            "timeout_seconds": timeout,
            "observed_exit_codes": {"host": None, "client": None},
            "terminations": terminations, "resource_updated_utc": resource_updated,
        })
    checks["original_failed_wait_preserved"] = failed_wait_ok
    if not failed_wait_ok:
        errors.append(
            "sidecar does not exactly preserve an original paired no-exit watchdog failure")

    resources_ok = (
        resource_bound is not None and not resources.get("errors") and
        resources.get("subclaims", {}).get("bounded_resource_samples") == STATUS_PASSED)
    checks["bounded_eleven_point_resources"] = resources_ok
    if not resources_ok:
        errors.append("reconciliation requires a passing bounded eleven-point resource series")

    attestation = document.get("operator_attestation")
    attestation_ok = (
        isinstance(attestation, dict) and
        set(attestation) == {"normal_ui_exit_observed", "forced_or_killed"} and
        attestation.get("normal_ui_exit_observed") is True and
        attestation.get("forced_or_killed") is False)
    checks["normal_ui_exit_attestation"] = attestation_ok
    if not attestation_ok:
        errors.append(
            "reconciliation requires explicit normal UI exit and no-force/no-kill attestation")

    tick_ok = (
        observed_deadlock_interval.get("status") == STATUS_PASSED and
        selected is not None and len(selected) == REQUIRED_CYCLES and
        observed_deadlock_interval.get("cycles") == [
            cycle.get("cycle") for cycle in selected] and
        all(len(observed_deadlock_interval.get("role_tick_orders", {}).get(role, [])) ==
                REQUIRED_CYCLES for role in ("host", "client")))
    checks["selected_ten_cycle_tick_progress"] = tick_ok
    if not tick_ok:
        errors.append(
            "reconciliation requires all ten selected later-Tick terminal progress chains")

    callback_ok = callback_boundaries_status == STATUS_PASSED
    checks["all_callback_boundaries"] = callback_ok
    if not callback_ok:
        errors.append("reconciliation requires globally valid later-Tick callback boundaries")

    proxy_ok = proxy_no_errors == STATUS_PASSED
    checks["no_proxy_errors_in_closed_streams"] = proxy_ok
    if not proxy_ok:
        errors.append("reconciliation requires closed proxy streams with no proxy errors")

    shutdown_ok = trace_shutdown == STATUS_PASSED
    checks["normal_proxy_and_emulator_shutdown"] = shutdown_ok
    if not shutdown_ok:
        errors.append("reconciliation requires normally closed proxy and lifecycle traces")

    roles_claim = finalized.get("roles")
    if not isinstance(roles_claim, dict) or set(roles_claim) != {"host", "client"}:
        errors.append("finalized_capture roles must contain exactly host and client")
        roles_claim = {}
    identity_ok = True
    marker_binding_ok = True
    marker_times_us: dict[str, int] = {}
    role_observations: dict[str, Any] = {}
    for role in ("host", "client"):
        claim = roles_claim.get(role)
        expected_claim_keys = {
            "pid", "process_identity", "process_exit_marker"}
        if not isinstance(claim, dict) or set(claim) != expected_claim_keys:
            errors.append(f"reconciliation {role} role binding has an inexact field set")
            identity_ok = False
            marker_binding_ok = False
            continue
        expected_pid = role_pids.get(role)
        resource_role = (
            resource_roles.get(role) if isinstance(resource_roles, dict) else None)
        resource_pid = resource_role.get("pid") if isinstance(resource_role, dict) else None
        claimed_pid = claim.get("pid")
        claimed_identity = _resource_process_identity(claim.get("process_identity"))
        resource_identity = _resource_process_identity(
            resource_role.get("process_identity") if isinstance(resource_role, dict) else None)
        if (not isinstance(claimed_pid, int) or isinstance(claimed_pid, bool) or
                claimed_pid != expected_pid or claimed_pid != resource_pid or
                claimed_identity is None or claimed_identity != resource_identity):
            errors.append(f"reconciliation {role} PID/process identity binding is invalid")
            identity_ok = False

        marker_path = root / role / "detector" / "process-exit.ini"
        label = f"{role}_process_exit_marker"
        bind_file(
            claim.get("process_exit_marker"), label, marker_path, maximum=1024 * 1024)
        marker_bound = bound_files.get(label)
        release_role = release_process_exit.get("roles", {}).get(role, {})
        if marker_bound is None:
            marker_binding_ok = False
            continue
        try:
            marker_values = _parse_simple_ini(marker_bound[1], marker_bound[0])
        except EvidenceError as error:
            errors.append(str(error))
            marker_binding_ok = False
            continue
        marker_pid = _canonical_ini_decimal(
            marker_values.get("pid"), 1, MAX_WINDOWS_PID)
        marker_time_ms = _canonical_ini_decimal(
            marker_values.get("utc_unix_ms"), 1, 0x7FFFFFFFFFFFFFFF)
        marker_identity = _resource_process_identity({
            "creation_time_100ns": (
                claimed_identity["creation_time_100ns"] if claimed_identity else 1),
            "image_path": marker_values.get("process_image"),
        })
        role_marker_ok = (
            release_process_exit.get("status") == STATUS_PASSED and
            release_role.get("status") == STATUS_PASSED and
            bound_path_matches.get(label) is True and
            release_role.get("marker_sha256") == marker_bound[2]["sha256"] and
            marker_pid == claimed_pid and marker_time_ms is not None and
            claimed_identity is not None and marker_identity is not None and
            marker_identity["image_path"] == claimed_identity["image_path"] and
            marker_values.get("status") == "zero_exit" and
            marker_values.get("exit_code") == "0" and
            marker_values.get("process_exit_observed") == "1" and
            marker_values.get("process_handle_retained_until_exit") == "1" and
            marker_values.get("process_image_verified_at_launch") == "1")
        if not role_marker_ok:
            errors.append(
                f"reconciliation {role} marker is not the exact retained-handle zero exit")
            marker_binding_ok = False
        else:
            marker_times_us[role] = marker_time_ms * 1000
        role_observations[role] = {
            "pid": claimed_pid,
            "process_identity": claimed_identity,
            "marker": marker_bound[2],
            "marker_utc_unix_ms": marker_time_ms,
        }

    checks["exact_process_identity_binding"] = identity_ok
    retained_zero_exit_ok = marker_binding_ok and (
        set(marker_times_us) == {"host", "client"})

    immutable_ok = (
        set(bound_files) == {
            "original_resource_evidence", "controller_state", "final_manifest",
            "launch_manifest",
            "host_process_exit_marker", "client_process_exit_marker"} and
        all(bound_path_matches.get(label) is True for label in bound_files) and
        resource_hash_ok and
        state_bound is not None and final_bound is not None and launch_bound is not None and
        artifact_root_ok and state_hash_ok and final_hash_ok and launch_hash_ok and
        manifest.get("status") == STATUS_PASSED)
    checks["immutable_file_hash_bindings"] = immutable_ok
    if not immutable_ok:
        errors.append("reconciliation immutable file/hash bindings are incomplete")

    bounded = document.get("bounded_exit")
    bounded_shape_ok = (
        isinstance(bounded, dict) and
        set(bounded) == {
            "anchor", "anchor_time_utc", "selected_cycles", "maximum_seconds"} and
        bounded.get("anchor") == "paired_after_cycle_10_sample" and
        isinstance(bounded.get("maximum_seconds"), int) and
        not isinstance(bounded.get("maximum_seconds"), bool) and
        bounded.get("maximum_seconds") == EXIT_RECONCILIATION_MAX_SECONDS)
    sample_times: dict[str, int] = {}
    if isinstance(resource_roles, dict):
        for role in ("host", "client"):
            role_doc = resource_roles.get(role)
            samples = role_doc.get("samples") if isinstance(role_doc, dict) else None
            cycle_ten = [
                sample for sample in samples if isinstance(sample, dict) and
                sample.get("cycle") == REQUIRED_CYCLES
            ] if isinstance(samples, list) else []
            if len(cycle_ten) == 1:
                observed_us = _utc_microseconds(cycle_ten[0].get("time_utc"))
                if observed_us is not None:
                    sample_times[role] = observed_us
    failed_recorded_us = _utc_microseconds(resource_updated)
    selected_cycles = [cycle.get("cycle") for cycle in selected] if selected else []
    anchor_literal = None
    if set(sample_times) == {"host", "client"} and sample_times["host"] == sample_times["client"]:
        resource_host = resource_roles.get("host") if isinstance(resource_roles, dict) else None
        host_samples = resource_host.get("samples") if isinstance(resource_host, dict) else None
        cycle_ten = [
            sample for sample in host_samples if isinstance(sample, dict) and
            sample.get("cycle") == REQUIRED_CYCLES
        ] if isinstance(host_samples, list) else []
        if len(cycle_ten) == 1:
            anchor_literal = cycle_ten[0].get("time_utc")
    timing_ok = (
        bounded_shape_ok and sample_times.get("host") == sample_times.get("client") and
        set(sample_times) == {"host", "client"} and
        set(marker_times_us) == {"host", "client"} and
        failed_recorded_us is not None and
        bounded.get("anchor_time_utc") == anchor_literal and
        bounded.get("selected_cycles") == selected_cycles)
    elapsed_us: dict[str, int] = {}
    if timing_ok:
        anchor_us = sample_times["host"]
        for role in ("host", "client"):
            elapsed_us[role] = marker_times_us[role] - anchor_us
        timing_ok = all(
            marker_times_us[role] > failed_recorded_us and
            failed_recorded_us > anchor_us and
            0 < elapsed_us[role] <= EXIT_RECONCILIATION_MAX_SECONDS * 1_000_000
            for role in ("host", "client"))
    checks["cycle10_to_marker_within_3600_seconds"] = timing_ok
    checks["launcher_retained_bounded_exit"] = retained_zero_exit_ok and timing_ok
    if not timing_ok:
        errors.append(
            "launcher exit markers are not after the recorded failure and within 3600 seconds "
            "of the paired cycle-10 sample")

    result["observations"] = {
        "original_resource_evidence": (
            resource_bound[2] if resource_bound is not None else None),
        "original_failed_wait": failure,
        "roles": role_observations,
        "cycle_10_sample_time_us": sample_times.get("host"),
        "resource_updated_time_us": failed_recorded_us,
        "marker_elapsed_from_cycle_10_us": elapsed_us,
        "maximum_interval_seconds": EXIT_RECONCILIATION_MAX_SECONDS,
    }
    result["subclaims"] = {
        name: STATUS_PASSED if checks[name] else STATUS_FAILED
        for name in subclaim_names
    }
    if errors:
        result["status"] = STATUS_FAILED
        result["reason"] = (
            "exit reconciliation is malformed, mismatched, or lacks a required independent gate")
    else:
        result["status"] = STATUS_PASSED
        result["reason"] = (
            "the original failed wait remains immutable while finalized launcher-retained "
            "handles prove normal zero exits within 3600 seconds of the paired cycle-10 sample")
    return result


def _observed_deadlock_interval(
        selected: Optional[list[dict[str, Any]]], host: ParsedProxy,
        client: ParsedProxy) -> dict[str, Any]:
    """Prove progress only across the selected ten-cycle observation window.

    This is deliberately narrower than a general no-deadlock assertion.  Each
    selected cycle must expose the exact terminal completion already used by
    the lifecycle criterion, and both role streams must show strictly advancing
    enclosing Tick orders from cycle to cycle.
    """
    result: dict[str, Any] = {
        "status": STATUS_UNPROVEN,
        "scope": "selected_ten_cycle_interval_only",
        "cycles": [cycle["cycle"] for cycle in selected] if selected else [],
        "role_tick_orders": {"host": [], "client": []},
        "evidence": [],
        "reason": "a fully proven selected ten-cycle interval is unavailable",
    }
    if not selected or len(selected) != REQUIRED_CYCLES:
        return result

    record_maps = {
        "host": {record.get("event_id"): record for record in host.records},
        "client": {record.get("event_id"): record for record in client.records},
    }
    criterion_ids = {
        "host": "host_destroy_success",
        "client": "client_leave_success",
    }
    missing: list[str] = []
    for cycle in selected:
        for role in ("host", "client"):
            criterion = _criterion_by_id(cycle, criterion_ids[role])
            completion_refs = [
                item for item in criterion.get("evidence", [])
                if isinstance(item, dict) and item.get("observation") == "completion"
            ]
            event_id = completion_refs[0].get("event_id") if len(completion_refs) == 1 else None
            record = record_maps[role].get(event_id)
            tick_order = record.get("tick_order") if record else None
            if (criterion.get("status") != STATUS_PASSED or not record or
                    record.get("direction") != "callback" or
                    not record.get("_tick_proof") or
                    not isinstance(tick_order, int)):
                missing.append(f"cycle {cycle['cycle']} {role} terminal Tick completion")
                continue
            result["role_tick_orders"][role].append(tick_order)
            result["evidence"].append(
                _event_ref(role, record, f"cycle {cycle['cycle']} terminal progress"))

    if missing:
        result["reason"] = "terminal Tick progress is missing for: " + ", ".join(missing)
        return result
    nonadvancing = [
        role for role, orders in result["role_tick_orders"].items()
        if len(orders) != REQUIRED_CYCLES or
        any(current <= previous for previous, current in zip(orders, orders[1:]))
    ]
    if nonadvancing:
        result["status"] = STATUS_FAILED
        result["reason"] = (
            "terminal Tick orders did not advance strictly across the selected interval for: " +
            ", ".join(nonadvancing))
        return result
    result["status"] = STATUS_PASSED
    result["reason"] = (
        "both role streams reached a later-Tick terminal completion in every selected cycle, "
        "with strictly advancing Tick orders; no claim is made outside this interval")
    return result


def analyze_capture(root: pathlib.Path,
                    resource_path: Optional[pathlib.Path] = None,
                    external_safety_path: Optional[pathlib.Path] = None,
                    exit_reconciliation_path: Optional[pathlib.Path] = None
                    ) -> dict[str, Any]:
    root = root.resolve()
    if not root.is_dir():
        raise EvidenceError(f"artifact root is not a directory: {root}")
    paths = {
        "host_proxy": root / "host" / "logs" / "proxy.jsonl",
        "client_proxy": root / "client" / "logs" / "proxy.jsonl",
        "host_lifecycle": root / "host" / "run" / "trace.jsonl",
        "client_lifecycle": root / "client" / "run" / "trace.jsonl",
        "host_runtime": root / "host" / "run" / "runtime.json",
        "client_runtime": root / "client" / "run" / "runtime.json",
        "capture_plan": root / "capture-plan.json",
        "controller_state": root / "m6-controller-state.json",
        "launch_manifest": root / "launch" / "launch-manifest.ini",
        "host_unity": root / "host" / "logs" / "unity.log",
        "client_unity": root / "client" / "logs" / "unity.log",
    }

    host = _parse_proxy(paths["host_proxy"], "host")
    client = _parse_proxy(paths["client_proxy"], "client")
    host_segments, host_segment_errors = _lifecycle_segments(paths["host_lifecycle"])
    client_segments, client_segment_errors = _lifecycle_segments(paths["client_lifecycle"])
    host_lifecycle = _parse_lifecycle(host_segments, "host", host_segment_errors)
    client_lifecycle = _parse_lifecycle(client_segments, "client", client_segment_errors)

    input_files: dict[str, dict[str, Any]] = {}
    for key, parsed, relative in (
        ("host_proxy", host, "host/logs/proxy.jsonl"),
        ("client_proxy", client, "client/logs/proxy.jsonl"),
    ):
        input_files[key] = {
            "path": str(parsed.path), "relative_path": relative,
            "byte_count": parsed.byte_count, "sha256": parsed.sha256 or None,
            "event_count": parsed.event_count,
            "stable_during_read": parsed.stable_during_read,
        }
    for role, lifecycle in (("host", host_lifecycle), ("client", client_lifecycle)):
        for metadata in lifecycle.input_files:
            suffix = pathlib.Path(metadata["relative_path"]).name.replace(".", "_")
            input_files[f"{role}_lifecycle_{suffix}"] = metadata

    control_binding = _control_binding(
        paths, host, client, host_lifecycle, client_lifecycle, input_files)

    integrity_errors = [
        *[f"host proxy: {error}" for error in host.errors],
        *[f"client proxy: {error}" for error in client.errors],
        *[f"host lifecycle: {error}" for error in host_lifecycle.errors],
        *[f"client lifecycle: {error}" for error in client_lifecycle.errors],
    ]
    warnings = [
        *[f"host proxy: {warning}" for warning in host.warnings],
        *[f"client proxy: {warning}" for warning in client.warnings],
        *[f"host lifecycle: {warning}" for warning in host_lifecycle.warnings],
        *[f"client lifecycle: {warning}" for warning in client_lifecycle.warnings],
    ]

    run_ids = host.run_ids | client.run_ids
    namespaces = host.namespaces | client.namespaces
    paired_ready = (
        len(host.run_ids) == len(client.run_ids) == 1 and host.run_ids == client.run_ids and
        len(host.instance_ids) == len(client.instance_ids) == 1 and
        host.instance_ids.isdisjoint(client.instance_ids) and
        len(host.namespaces) == len(client.namespaces) == 1 and
        host.namespaces == client.namespaces and
        host.pairing_values == client.pairing_values == {True} and
        len(host.pids) == len(client.pids) == 1 and host.pids.isdisjoint(client.pids)
    )
    if not paired_ready:
        integrity_errors.append(
            "proxy traces do not form one authoritative paired run with distinct instances/PIDs")
    if control_binding["status"] == STATUS_FAILED:
        integrity_errors.extend(
            f"control binding: {error}" for error in control_binding["errors"])
    if host_lifecycle.pids != host.pids:
        integrity_errors.append("host proxy and lifecycle PIDs differ")
    if client_lifecycle.pids != client.pids:
        integrity_errors.append("client proxy and lifecycle PIDs differ")

    run_id = next(iter(run_ids)) if len(run_ids) == 1 else None
    host_identity, host_puid = _identity_criterion(
        "host", host, host_lifecycle,
        {"EOS_Lobby_CreateLobby", "EOS_Lobby_DestroyLobby", "EOS_Lobby_LeaveLobby"})
    client_identity, client_puid = _identity_criterion(
        "client", client, client_lifecycle,
        {"EOS_LobbySearch_Find", "EOS_Lobby_JoinLobby", "EOS_Lobby_JoinLobbyById",
         "EOS_Lobby_LeaveLobby"})
    if host_puid and client_puid:
        if host_puid == client_puid:
            client_identity = _criterion(
                "client_distinct_product_user_id", STATUS_FAILED,
                "host and client used the same run-keyed ProductUserId",
                [], host_product_user_id=host_puid,
                client_product_user_id=client_puid)
        elif client_identity["status"] == STATUS_PASSED:
            client_identity["criterion"] = "client_distinct_product_user_id"
            client_identity["reason"] += "; it differs from the host PUID"
            client_identity["host_product_user_id"] = host_puid
        else:
            client_identity["criterion"] = "client_distinct_product_user_id"
    else:
        client_identity["criterion"] = "client_distinct_product_user_id"

    operations = {
        "host_create": _async_operations(host, "EOS_Lobby_CreateLobby"),
        "host_destroy": _async_operations(host, "EOS_Lobby_DestroyLobby"),
        "host_leave": _async_operations(host, "EOS_Lobby_LeaveLobby"),
        "client_find": _async_operations(client, "EOS_LobbySearch_Find"),
        "client_join": _async_operations(client, "EOS_Lobby_JoinLobby"),
        "client_join_by_id": _async_operations(client, "EOS_Lobby_JoinLobbyById"),
        "client_leave": _async_operations(client, "EOS_Lobby_LeaveLobby"),
    }
    owner_leave_terminals = _bind_owner_leave_terminals(
        operations["host_leave"], host_lifecycle)
    create_operations = operations["host_create"]
    create_operations.sort(key=lambda item: item.get("call", {}).get("time_us", 0))
    cycles: list[dict[str, Any]] = []
    for index, operation in enumerate(create_operations, 1):
        next_time = None
        if index < len(create_operations):
            candidate = create_operations[index].get("call", {}).get("time_us")
            next_time = candidate if isinstance(candidate, int) else None
        cycles.append(_build_cycle(
            index, operation, next_time, host, client, host_puid, client_puid, operations,
            owner_leave_terminals))

    selected: Optional[list[dict[str, Any]]] = None
    for offset in range(0, max(0, len(cycles) - REQUIRED_CYCLES + 1)):
        window = cycles[offset:offset + REQUIRED_CYCLES]
        lobby_ids = [cycle.get("lobby_id") for cycle in window]
        if (all(cycle["status"] == STATUS_PASSED for cycle in window) and
                all(_valid_lobby(value) for value in lobby_ids) and
                len(set(lobby_ids)) == REQUIRED_CYCLES):
            selected = window
            break

    lifecycle_ids = [
        "host_create_success", "client_find_discovery",
        "discovered_lobby_details_match", "client_join_success",
        "identical_two_member_rosters", "appropriate_lobby_member_notifications",
        "client_leave_success", "host_destroy_success",
    ]
    dod: list[dict[str, Any]] = [host_identity, client_identity]
    dod.extend(_aggregate_cycle_criterion(identifier, cycles, selected)
               for identifier in lifecycle_ids)

    continuous_process = (
        paired_ready and host_lifecycle.run_starts == client_lifecycle.run_starts == 1 and
        len(host.pids) == len(client.pids) == 1 and
        control_binding["status"] == STATUS_PASSED)
    if selected and continuous_process:
        ten_cycle = _criterion(
            "ten_consecutive_cycles_without_windows_restart", STATUS_PASSED,
            "ten adjacent cycles passed in one paired trace namespace with one uninterrupted "
            "host PID and one uninterrupted client PID",
            [], cycles=[cycle["cycle"] for cycle in selected],
            host_pid=next(iter(host.pids)), client_pid=next(iter(client.pids)))
    elif len(cycles) >= REQUIRED_CYCLES and any(
            cycle["status"] == STATUS_FAILED for cycle in cycles):
        ten_cycle = _criterion(
            "ten_consecutive_cycles_without_windows_restart", STATUS_FAILED,
            "ten or more cycles were attempted, but no consecutive ten-cycle passing window exists")
    else:
        ten_cycle = _criterion(
            "ten_consecutive_cycles_without_windows_restart", STATUS_UNPROVEN,
            "ten adjacent fully proven cycles in one uninterrupted process pair were not observed",
            [], observed_cycle_count=len(cycles))
    dod.append(ten_cycle)

    callback_aggregate = _all_callback_boundaries(
        host, client, _aggregate_cycle_criterion(
            "callbacks_deferred_to_later_tick", cycles, selected))
    dod.append(callback_aggregate)

    unity = {
        "host": _scan_unity_log(paths["host_unity"]),
        "client": _scan_unity_log(paths["client_unity"]),
    }
    for role, scan in unity.items():
        if scan["error"]:
            integrity_errors.append(f"{role} Unity log: {scan['error']}")
        if scan["sha256"]:
            input_files[f"{role}_unity"] = {
                "path": scan["path"],
                "relative_path": f"{role}/logs/unity.log",
                "byte_count": scan["byte_count"],
                "sha256": scan["sha256"],
                "stable_during_read": scan["stable_during_read"],
            }
    role_pids = {
        "host": next(iter(host.pids)) if len(host.pids) == 1 else None,
        "client": next(iter(client.pids)) if len(client.pids) == 1 else None,
    }
    resources = _resource_check(resource_path, run_id, role_pids, selected)
    host_close_status = _proxy_close_status(host)
    client_close_status = _proxy_close_status(client)
    paired_close_status = _status((host_close_status, client_close_status))
    proxy_no_errors = (
        STATUS_FAILED if host.proxy_errors or client.proxy_errors else paired_close_status)
    if paired_close_status == STATUS_FAILED:
        trace_shutdown = STATUS_FAILED
    elif (paired_close_status == STATUS_PASSED and
          host_lifecycle.shutdowns == client_lifecycle.shutdowns == 1):
        trace_shutdown = STATUS_PASSED
    else:
        trace_shutdown = STATUS_UNPROVEN
    native_detector = _native_asan_detector(
        root, paths, role_pids, selected, trace_shutdown, control_binding, input_files)
    release_process_exit = _release_process_exit_evidence(
        root, paths, role_pids, trace_shutdown, control_binding, input_files)
    manifest = _manifest_binding(root, input_files, control_binding)
    if native_detector["status"] == STATUS_PASSED:
        if manifest["status"] == STATUS_FAILED:
            native_detector["status"] = STATUS_FAILED
            native_detector["reason"] = (
                "native ASan semantics passed, but finalized artifact hash binding failed")
        elif manifest["status"] != STATUS_PASSED:
            native_detector["status"] = STATUS_UNPROVEN
            native_detector["reason"] = (
                "native ASan semantics lack a passing finalized artifact hash binding")
    external_safety = _external_safety_check(
        external_safety_path, resource_path, resources, control_binding)
    observed_deadlock_interval = _observed_deadlock_interval(selected, host, client)
    exit_reconciliation = _exit_reconciliation_check(
        exit_reconciliation_path, root, resource_path, run_id, role_pids,
        selected, resources, control_binding, manifest, release_process_exit,
        trace_shutdown, observed_deadlock_interval, proxy_no_errors,
        callback_aggregate["status"], input_files)
    legacy_detector_status = resources["subclaims"]["use_after_free_detector"]
    release_profile = (
        control_binding.get("execution_profile") == RELEASE_EXECUTION_PROFILE)
    if release_profile:
        if external_safety["status"] == STATUS_FAILED:
            resources["subclaims"]["use_after_free_detector"] = STATUS_FAILED
        elif external_safety["status"] == STATUS_PASSED:
            resources["subclaims"]["use_after_free_detector"] = STATUS_PASSED
        else:
            resources["subclaims"]["use_after_free_detector"] = STATUS_UNPROVEN
        resources["subclaims"]["clean_process_termination"] = _status((
            resources["subclaims"]["clean_process_termination"],
            release_process_exit["status"],
        ))
        if exit_reconciliation["status"] == STATUS_PASSED:
            resources["subclaims"]["clean_process_termination"] = STATUS_PASSED
        elif exit_reconciliation["status"] == STATUS_FAILED:
            resources["subclaims"]["clean_process_termination"] = STATUS_FAILED
    elif STATUS_FAILED in {legacy_detector_status, native_detector["status"]}:
        resources["subclaims"]["use_after_free_detector"] = STATUS_FAILED
    elif native_detector["status"] == STATUS_PASSED:
        resources["subclaims"]["use_after_free_detector"] = STATUS_PASSED
    else:
        resources["subclaims"]["use_after_free_detector"] = STATUS_UNPROVEN
    resources["observations"]["native_asan_detector"] = native_detector
    resources["observations"]["release_process_exit"] = release_process_exit
    resources["observations"]["external_safety"] = external_safety
    resources["observations"]["exit_reconciliation"] = exit_reconciliation
    resources["status"] = _status(resources["subclaims"].values())
    if resources["errors"]:
        resources["status"] = STATUS_FAILED

    resource_watchdog_status = resources["subclaims"]["deadlock_watchdog"]
    observed_progress_status = observed_deadlock_interval["status"]
    if exit_reconciliation["status"] == STATUS_PASSED:
        # Preserve the original failed watchdog in resource_evidence while
        # promoting only the narrower, separately proven selected interval.
        deadlock_status = STATUS_PASSED
    elif exit_reconciliation["status"] == STATUS_FAILED:
        deadlock_status = STATUS_FAILED
    elif STATUS_FAILED in {resource_watchdog_status, observed_progress_status}:
        deadlock_status = STATUS_FAILED
    elif STATUS_PASSED in {resource_watchdog_status, observed_progress_status}:
        deadlock_status = STATUS_PASSED
    else:
        deadlock_status = STATUS_UNPROVEN
    crash_markers = [
        marker for role in unity.values() for marker in role["explicit_crash_markers"]
    ]
    if crash_markers or host_lifecycle.explicit_error_events or client_lifecycle.explicit_error_events:
        explicit_crash = STATUS_FAILED
    elif trace_shutdown == STATUS_PASSED:
        explicit_crash = STATUS_PASSED
    else:
        explicit_crash = STATUS_UNPROVEN
    safety_subclaims = {
        "no_proxy_errors_in_closed_streams": proxy_no_errors,
        "normal_proxy_and_emulator_shutdown": trace_shutdown,
        "unity_logs_stable_and_present": (
            STATUS_FAILED if any(scan["error"] for scan in unity.values()) else
            STATUS_PASSED if all(scan["present"] and scan["stable_during_read"]
                                 for scan in unity.values()) else STATUS_UNPROVEN),
        "no_explicit_crash_signal": explicit_crash,
        "clean_process_termination": resources["subclaims"]["clean_process_termination"],
        "resource_evidence_integrity": (
            STATUS_FAILED if resources["errors"] else
            STATUS_PASSED if resources["present"] else STATUS_UNPROVEN),
        "no_deadlock_during_observed_ten_cycle_interval": deadlock_status,
        "bounded_resource_samples": resources["subclaims"]["bounded_resource_samples"],
        "use_after_free_detector": resources["subclaims"]["use_after_free_detector"],
    }
    if release_profile:
        safety_subclaims["release_process_exit_evidence_integrity"] = (
            STATUS_FAILED if release_process_exit["errors"] else
            STATUS_PASSED if release_process_exit["status"] == STATUS_PASSED else
            STATUS_UNPROVEN)
        safety_subclaims["external_safety_evidence_integrity"] = (
            STATUS_FAILED if external_safety["errors"] else
            STATUS_PASSED if external_safety["status"] == STATUS_PASSED else
            STATUS_UNPROVEN)
        if exit_reconciliation_path is not None:
            safety_subclaims["launcher_retained_bounded_exit"] = (
                exit_reconciliation["subclaims"]["launcher_retained_bounded_exit"])
            safety_subclaims["exit_reconciliation_evidence_integrity"] = (
                STATUS_FAILED if exit_reconciliation["errors"] else
                STATUS_PASSED if exit_reconciliation["status"] == STATUS_PASSED else
                STATUS_UNPROVEN)
    else:
        safety_subclaims["native_detector_evidence_integrity"] = (
            STATUS_FAILED if native_detector["errors"] else
            STATUS_PASSED if native_detector["status"] == STATUS_PASSED else
            STATUS_UNPROVEN)
    safety_status = _status(safety_subclaims.values())
    safety = _criterion(
        "no_crash_deadlock_use_after_free_or_unbounded_growth", safety_status,
        (
            "closed traces, contemporaneous or separately reconciled normal exits, deadlock "
            "evidence, detector evidence, and the bounded eleven-point resource series all passed"
            if safety_status == STATUS_PASSED else
            "runtime safety is not promoted without closed streams plus explicit termination, "
            "observed deadlock progress/watchdog, profile-appropriate file-bound detector "
            "evidence, and bounded cycle samples"
        ), [], subclaims=safety_subclaims,
        explicit_crash_markers=crash_markers,
        observed_deadlock_interval=observed_deadlock_interval,
        resource_evidence=resources)
    dod.append(safety)

    if resources["errors"]:
        integrity_errors.extend(
            f"resource evidence: {error}" for error in resources["errors"])
    if native_detector["errors"]:
        integrity_errors.extend(
            f"native detector: {error}" for error in native_detector["errors"])
    if release_process_exit["errors"]:
        integrity_errors.extend(
            f"Release process exit: {error}" for error in release_process_exit["errors"])
    if external_safety["errors"]:
        integrity_errors.extend(
            f"external safety evidence: {error}" for error in external_safety["errors"])
    if exit_reconciliation["errors"]:
        integrity_errors.extend(
            f"exit reconciliation evidence: {error}"
            for error in exit_reconciliation["errors"])
    if manifest["status"] == STATUS_FAILED:
        integrity_errors.extend(manifest["errors"])
    integrity_status = STATUS_FAILED if integrity_errors else STATUS_PASSED
    overall_status = _status(item["status"] for item in dod)
    if control_binding["status"] == STATUS_UNPROVEN and overall_status == STATUS_PASSED:
        overall_status = STATUS_UNPROVEN
    if integrity_status != STATUS_PASSED:
        overall_status = STATUS_FAILED

    state_status = None
    if paths["controller_state"].is_file():
        try:
            state_status = _read_json(paths["controller_state"], "controller state").get("status")
        except EvidenceError as error:
            warnings.append(str(error))

    return {
        "artifact_kind": "ror2_m6_semantic_evidence_report",
        "schema_version": SCHEMA_VERSION,
        "artifact_root": str(root),
        "analysis_mode": "offline_fail_closed_trace_only",
        "required_cycle_count": REQUIRED_CYCLES,
        "input_files": input_files,
        "capture_state": {
            "controller_status": state_status,
            "control_binding": control_binding,
            "final_manifest_binding": manifest,
            "all_trace_files_stable_during_read": all(
                item["stable_during_read"] for item in input_files.values()),
        },
        "evidence_integrity": {
            "status": integrity_status,
            "authoritative_pairing_ready": paired_ready,
            "run_id": run_id,
            "identity_namespace": next(iter(namespaces)) if len(namespaces) == 1 else None,
            "errors": integrity_errors,
            "warnings": warnings,
            "proxy_error_count": len(host.proxy_errors) + len(client.proxy_errors),
        },
        "cycle_count_observed": len(cycles),
        "selected_consecutive_cycles": (
            [cycle["cycle"] for cycle in selected] if selected else []),
        "cycles": cycles,
        "definition_of_done": {
            "criteria": dod,
            "overall_status": overall_status,
        },
        "unity_crash_signal_scan": unity,
        "inference_boundaries": [
            "PNG presence, filename, dimensions, and hashes are never UI-semantic evidence.",
            "A successful Find callback alone is not discovery; count, result-copy, and details "
            "records must bind it to the host lobby.",
            "Public-attribute equality covers only valid public attributes explicitly copied by "
            "both roles; it does not infer attributes the game never queried.",
            "A callback after a return is not later-Tick proof unless its tick_order names an "
            "enclosing Tick whose call and return are both present.",
            "Absence of crash text or proxy_error records in an unclosed stream is not proof of safety.",
            "Resource bounds and normal sampled-process termination require the explicit optional "
            "resource-evidence schema. Instrumented live captures require the finalized schema-v2, "
            "per-role asan_dynamic_native_log_v1 artifact chain. Explicitly uninstrumented Release "
            "captures instead require --external-safety-evidence binding the live resource series, "
            "a pinned same-process 40-cycle ASan harness, and a pinned deliberate heap-UAF canary. "
            "A supplied --exit-reconciliation-evidence sidecar may preserve an original failed "
            "exit wait while adding only a finalized, hash-bound launcher-retained zero-exit "
            "observation within 3600 seconds of the paired cycle-10 sample. "
            "Its normal-UI and no-force/no-kill facts remain explicit operator attestations; "
            "zero exits, retained handles, identities, hashes, and UTC timestamps are the "
            "machine-bound facts. The bounded interval is wall-clock evidence, not a monotonic "
            "duration measurement. "
            "Legacy detector text is never promoted. "
            "Only deadlock progress within the selected ten-cycle interval may additionally be "
            "proven by strictly advancing terminal Tick evidence.",
            "Observed ten-cycle Tick progress is not a claim about deadlock freedom before, "
            "after, or outside that exact interval.",
            "This report covers lobby membership only and makes no M7 gameplay claim.",
        ],
    }


def _write_json(path: pathlib.Path, value: dict[str, Any], pretty: bool) -> None:
    path = path.resolve()
    path.parent.mkdir(parents=True, exist_ok=True)
    rendered = json.dumps(
        value, indent=2 if pretty else None, sort_keys=True,
        separators=None if pretty else (",", ":")) + "\n"
    descriptor, temporary_name = tempfile.mkstemp(
        prefix=path.name + ".", suffix=".tmp", dir=str(path.parent))
    temporary = pathlib.Path(temporary_name)
    try:
        with os.fdopen(descriptor, "w", encoding="utf-8", newline="\n") as stream:
            stream.write(rendered)
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temporary, path)
    finally:
        if temporary.exists():
            temporary.unlink()


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Offline, fail-closed semantic validator for a RoR2 M6 capture")
    parser.add_argument("--artifact-root", required=True, type=pathlib.Path)
    parser.add_argument(
        "--resource-evidence", type=pathlib.Path,
        help="optional ror2_m6_resource_evidence JSON; never inferred from screenshots")
    parser.add_argument(
        "--external-safety-evidence", type=pathlib.Path,
        help=("explicit ror2_m6_external_safety_evidence JSON for an uninstrumented "
              "Release-profile live capture"))
    parser.add_argument(
        "--exit-reconciliation-evidence", type=pathlib.Path,
        help=("strict ror2_m6_launcher_retained_exit_reconciliation_v1 sidecar preserving "
              "an original failed wait while binding finalized launcher-retained zero exits"))
    parser.add_argument("--output", type=pathlib.Path,
                        help="write JSON atomically instead of stdout")
    parser.add_argument("--pretty", action="store_true")
    parser.add_argument(
        "--require-pass", action="store_true",
        help="return exit status 1 unless all thirteen criteria pass")
    return parser


def main(argv: Optional[list[str]] = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        report = analyze_capture(
            args.artifact_root, args.resource_evidence, args.external_safety_evidence,
            args.exit_reconciliation_evidence)
        if args.output:
            _write_json(args.output, report, args.pretty)
        else:
            json.dump(
                report, sys.stdout, indent=2 if args.pretty else None,
                sort_keys=True, separators=None if args.pretty else (",", ":"))
            sys.stdout.write("\n")
    except (EvidenceError, OSError, UnicodeError, ValueError, RecursionError) as error:
        json.dump({
            "artifact_kind": "ror2_m6_semantic_evidence_error",
            "schema_version": SCHEMA_VERSION,
            "error": str(error),
        }, sys.stderr, sort_keys=True)
        sys.stderr.write("\n")
        return 2
    if args.require_pass and \
            report["definition_of_done"]["overall_status"] != STATUS_PASSED:
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
