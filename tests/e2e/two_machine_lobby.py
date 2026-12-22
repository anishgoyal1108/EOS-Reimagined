#!/usr/bin/env python3
"""Coordinate the SDK Lobby harness across two Windows PCs through an SMB share.

This script never launches Risk of Rain 2.  Each ``run-node`` invocation starts exactly one
locally built ``lobby_node`` process, while ``coordinate`` uses only files in the prepared shared
session to exchange identities and release the leave/destroy gates.
"""

from __future__ import annotations

import argparse
import hashlib
import hmac
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import socket
import subprocess
import sys
import threading
import time
import uuid
from typing import Any, Callable, Dict, IO, List, Optional, Sequence, Tuple


SCHEMA_VERSION = 2
PROTOCOL = "eosr-two-machine-lobby"
MACHINE_PROOF_METHOD = "windows-machine-guid-hmac-sha256-v1"
ROLES = ("host", "client")
HOST_PLACEHOLDER_ID = "host-pending"
CLIENT_PLACEHOLDER_ID = "client-pending"
DEFAULT_PORTS = (45940, 45949)
REQUIRED_EVIDENCE = ("config", "runtime", "trace", "stdout", "stderr")
SESSION_ID_PATTERN = re.compile(r"^[A-Za-z0-9._-]{1,80}$")
PRODUCT_USER_ID_PATTERN = re.compile(r"^[0-9a-f]{32}$")
SHA256_PATTERN = re.compile(r"^[0-9a-f]{64}$")


class HarnessFailure(RuntimeError):
    pass


def _utc_now() -> str:
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())


def _atomic_write_text(path: Path, content: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(f".{path.name}.{uuid.uuid4().hex}.tmp")
    temporary.write_text(content, encoding="utf-8")
    os.replace(temporary, path)


def _atomic_write_json(path: Path, value: Dict[str, Any]) -> None:
    _atomic_write_text(path, json.dumps(value, indent=2, sort_keys=True) + "\n")


def _exclusive_write_json(path: Path, value: Dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL
    descriptor = os.open(str(path), flags, 0o600)
    try:
        with os.fdopen(descriptor, "w", encoding="utf-8", newline="\n") as stream:
            descriptor = -1
            json.dump(value, stream, indent=2, sort_keys=True)
            stream.write("\n")
            stream.flush()
    finally:
        if descriptor >= 0:
            os.close(descriptor)


def _read_json_object(path: Path, label: str) -> Dict[str, Any]:
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        raise HarnessFailure(f"{label} is not valid JSON: {error}") from error
    if not isinstance(value, dict):
        raise HarnessFailure(f"{label} is not a JSON object")
    return value


def _sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        while True:
            chunk = stream.read(1024 * 1024)
            if not chunk:
                return digest.hexdigest()
            digest.update(chunk)


def _harness_sha256() -> str:
    return _sha256(Path(__file__).resolve())


def _normalize_machine_guid(value: str) -> str:
    normalized = value.strip().strip("{}").replace("-", "").casefold()
    if re.fullmatch(r"[0-9a-f]{32}", normalized) is None:
        raise HarnessFailure("Windows MachineGuid has an unsupported format")
    return normalized


def _read_windows_machine_guid() -> str:
    if sys.platform != "win32":
        raise HarnessFailure(
            "physical two-machine evidence requires Windows MachineGuid on each role PC"
        )
    try:
        import winreg

        access = winreg.KEY_READ | getattr(winreg, "KEY_WOW64_64KEY", 0)
        with winreg.OpenKey(
            winreg.HKEY_LOCAL_MACHINE,
            r"SOFTWARE\Microsoft\Cryptography",
            0,
            access,
        ) as key:
            value, value_type = winreg.QueryValueEx(key, "MachineGuid")
    except (ImportError, OSError) as error:
        raise HarnessFailure("could not read Windows MachineGuid") from error
    if value_type not in (winreg.REG_SZ, winreg.REG_EXPAND_SZ) or not isinstance(value, str):
        raise HarnessFailure("Windows MachineGuid is not a string")
    return _normalize_machine_guid(value)


def _derive_machine_proof(plan: Dict[str, Any], machine_guid: str) -> Dict[str, str]:
    machine_proof = plan.get("machine_proof")
    if not isinstance(machine_proof, dict):
        raise HarnessFailure("session plan has no machine-proof policy")
    salt = machine_proof.get("salt")
    harness_sha256 = machine_proof.get("harness_sha256")
    if (
        not isinstance(salt, str)
        or SHA256_PATTERN.fullmatch(salt) is None
        or not isinstance(harness_sha256, str)
        or SHA256_PATTERN.fullmatch(harness_sha256) is None
    ):
        raise HarnessFailure("session plan has an invalid machine-proof policy")
    normalized_guid = _normalize_machine_guid(machine_guid)
    message = "\0".join(
        (PROTOCOL, str(SCHEMA_VERSION), harness_sha256, normalized_guid)
    ).encode("ascii")
    digest = hmac.new(bytes.fromhex(salt), message, hashlib.sha256).hexdigest()
    return {"method": MACHINE_PROOF_METHOD, "sha256": digest}


def _local_machine_proof(plan: Dict[str, Any]) -> Dict[str, str]:
    return _derive_machine_proof(plan, _read_windows_machine_guid())


def _validated_machine_proof(value: Any, label: str) -> str:
    if (
        not isinstance(value, dict)
        or value.get("method") != MACHINE_PROOF_METHOD
        or not isinstance(value.get("sha256"), str)
        or SHA256_PATTERN.fullmatch(value["sha256"]) is None
    ):
        raise HarnessFailure(f"{label} has an invalid machine proof")
    return value["sha256"]


def _metadata(path: Path, root: Path) -> Dict[str, Any]:
    return {
        "path": path.relative_to(root).as_posix(),
        "bytes": path.stat().st_size,
        "sha256": _sha256(path),
    }


def _binary_metadata(path: Path) -> Dict[str, Any]:
    return {
        "name": path.name,
        "bytes": path.stat().st_size,
        "sha256": _sha256(path),
    }


def _validated_binary_metadata(value: Any, label: str) -> Dict[str, Any]:
    if (
        not isinstance(value, dict)
        or not isinstance(value.get("name"), str)
        or not value["name"]
        or Path(value["name"]).name != value["name"]
        or not isinstance(value.get("bytes"), int)
        or value["bytes"] < 1
        or not isinstance(value.get("sha256"), str)
        or SHA256_PATTERN.fullmatch(value["sha256"]) is None
    ):
        raise HarnessFailure(f"{label} has invalid binary provenance")
    return value


def _parse_ports(text: str) -> Tuple[int, int]:
    match = re.fullmatch(r"([0-9]{1,5})-([0-9]{1,5})", text)
    if match is None:
        raise argparse.ArgumentTypeError("ports must be FIRST-LAST")
    first, last = (int(match.group(1)), int(match.group(2)))
    if first < 1 or last > 65535 or first > last or last - first + 1 > 64:
        raise argparse.ArgumentTypeError("port range must contain 1-64 valid ascending ports")
    return first, last


def _validate_timeout(value: float, label: str) -> float:
    if value <= 0 or value > 300:
        raise HarnessFailure(f"{label} must be in (0, 300]")
    return value


def _is_unc_path(path: Path) -> bool:
    text = str(path)
    return text.startswith("\\\\") or text.startswith("//")


def prepare_session(
    share_root: Path,
    session_id: Optional[str] = None,
    ports: Tuple[int, int] = DEFAULT_PORTS,
    peer_timeout: float = 30.0,
    search_timeout: float = 15.0,
    join_timeout: float = 15.0,
    coordination_timeout: float = 120.0,
) -> Path:
    """Create one immutable shared plan without deleting or reusing prior evidence."""

    for value, label in (
        (peer_timeout, "peer timeout"),
        (search_timeout, "search timeout"),
        (join_timeout, "join timeout"),
        (coordination_timeout, "coordination timeout"),
    ):
        _validate_timeout(value, label)
    if session_id is None:
        session_id = time.strftime("lobby-%Y%m%d-%H%M%S-", time.gmtime()) + uuid.uuid4().hex[:8]
    if SESSION_ID_PATTERN.fullmatch(session_id) is None:
        raise HarnessFailure("session id must use only letters, digits, dot, underscore, or dash")

    share_root.mkdir(parents=True, exist_ok=True)
    session_dir = share_root / session_id
    session_dir.mkdir(parents=False, exist_ok=False)
    for name in ("claims", "control", "evidence", "state", "streams"):
        (session_dir / name).mkdir()

    token = uuid.uuid4().hex[:16]
    plan: Dict[str, Any] = {
        "schema_version": SCHEMA_VERSION,
        "protocol": PROTOCOL,
        "session_id": session_id,
        "created_utc": _utc_now(),
        "execution": {
            "status": "pending",
            "reason": "prepared only; no two-machine result exists until coordinate completes",
        },
        "machine_proof": {
            "method": MACHINE_PROOF_METHOD,
            "salt": secrets.token_hex(32),
            "harness_sha256": _harness_sha256(),
        },
        "run_id": f"two-pc-{token}",
        "lobby_id_placeholder": f"eosr-two-pc-{token}",
        "discovery_ports": [ports[0], ports[1]],
        "timeouts_ms": {
            "peer": round(peer_timeout * 1000),
            "search": round(search_timeout * 1000),
            "join": round(join_timeout * 1000),
            "coordination": round(coordination_timeout * 1000),
        },
        "contract": {
            "bucket_id": "gbx_internal",
            "lobby_attribute": {"key": "build_id", "value": f"two-pc-{token}"},
            "member_attribute": {"key": "player_count", "value": "1"},
            "member_count": 2,
        },
    }
    _atomic_write_json(session_dir / "session.json", plan)
    return session_dir


def load_plan(session_dir: Path) -> Dict[str, Any]:
    plan = _read_json_object(session_dir / "session.json", "session plan")
    if plan.get("schema_version") != SCHEMA_VERSION or plan.get("protocol") != PROTOCOL:
        raise HarnessFailure("session plan has an unsupported schema or protocol")
    session_id = plan.get("session_id")
    if not isinstance(session_id, str) or SESSION_ID_PATTERN.fullmatch(session_id) is None:
        raise HarnessFailure("session plan has an invalid session_id")
    for field in ("run_id", "lobby_id_placeholder"):
        if not isinstance(plan.get(field), str) or not plan[field]:
            raise HarnessFailure(f"session plan has an invalid {field}")
    machine_proof = plan.get("machine_proof")
    if (
        not isinstance(machine_proof, dict)
        or machine_proof.get("method") != MACHINE_PROOF_METHOD
        or not isinstance(machine_proof.get("salt"), str)
        or SHA256_PATTERN.fullmatch(machine_proof["salt"]) is None
        or not isinstance(machine_proof.get("harness_sha256"), str)
        or SHA256_PATTERN.fullmatch(machine_proof["harness_sha256"]) is None
    ):
        raise HarnessFailure("session plan has an invalid machine-proof policy")
    if not hmac.compare_digest(machine_proof["harness_sha256"], _harness_sha256()):
        raise HarnessFailure("session plan was prepared with a different harness build")
    ports = plan.get("discovery_ports")
    if (
        not isinstance(ports, list)
        or len(ports) != 2
        or not all(isinstance(value, int) for value in ports)
        or ports[0] < 1
        or ports[1] > 65535
        or ports[0] > ports[1]
        or ports[1] - ports[0] + 1 > 64
    ):
        raise HarnessFailure("session plan has an invalid discovery port range")
    timeouts = plan.get("timeouts_ms")
    if not isinstance(timeouts, dict):
        raise HarnessFailure("session plan has no timeout map")
    for name in ("peer", "search", "join", "coordination"):
        value = timeouts.get(name)
        if not isinstance(value, int) or value < 1 or value > 300000:
            raise HarnessFailure(f"session plan has an invalid {name} timeout")
    return plan


def _copy_file_atomic(source: Path, destination: Path) -> None:
    destination.parent.mkdir(parents=True, exist_ok=True)
    temporary = destination.with_name(f".{destination.name}.{uuid.uuid4().hex}.tmp")
    shutil.copyfile(source, temporary)
    os.replace(temporary, destination)


def _validate_json_file(path: Path, label: str) -> None:
    _read_json_object(path, label)


def _validate_json_lines(path: Path, label: str) -> None:
    records = 0
    try:
        with path.open("r", encoding="utf-8") as stream:
            for line_number, raw in enumerate(stream, start=1):
                if not raw.strip():
                    continue
                records += 1
                try:
                    value = json.loads(raw)
                except json.JSONDecodeError as error:
                    raise HarnessFailure(
                        f"{label} line {line_number} is not valid JSON: {error}"
                    ) from error
                if not isinstance(value, dict):
                    raise HarnessFailure(f"{label} line {line_number} is not an object")
    except OSError as error:
        raise HarnessFailure(f"could not read {label}: {error}") from error
    if records == 0:
        raise HarnessFailure(f"{label} has no JSON records")


def _capture_role_evidence(
    session_dir: Path,
    role: str,
    sources: Dict[str, Path],
    node_path: Path,
    dll_path: Path,
    expected_binaries: Dict[str, Dict[str, Any]],
    harness_sha256: str,
    machine_proof: Dict[str, str],
) -> Tuple[Dict[str, Any], List[str]]:
    destination_root = session_dir / "evidence" / role
    destination_root.mkdir(parents=False, exist_ok=False)
    filenames = {
        "config": "eos_reimagined.json",
        "runtime": "runtime.json",
        "trace": "trace.jsonl",
        "stdout": "stdout.jsonl",
        "stderr": "stderr.log",
    }
    artifacts: Dict[str, Any] = {}
    errors: List[str] = []
    for name in REQUIRED_EVIDENCE:
        source = sources[name]
        destination = destination_root / filenames[name]
        if not source.is_file():
            errors.append(f"missing {name}: {source.name}")
            continue
        try:
            _copy_file_atomic(source, destination)
            if name in ("config", "runtime"):
                _validate_json_file(destination, f"{role} {name}")
            elif name in ("trace", "stdout"):
                _validate_json_lines(destination, f"{role} {name}")
            artifacts[name] = _metadata(destination, destination_root)
        except (OSError, HarnessFailure) as error:
            errors.append(f"invalid {name}: {error}")

    observed_binaries: Dict[str, Dict[str, Any]] = {}
    for name, path in (("node", node_path), ("dll", dll_path)):
        try:
            observed = _binary_metadata(path)
            observed_binaries[name] = observed
            if observed != expected_binaries.get(name):
                errors.append(f"{name} binary changed after the role claim")
        except OSError as error:
            errors.append(f"could not re-hash {name} binary: {error}")

    manifest: Dict[str, Any] = {
        "schema_version": SCHEMA_VERSION,
        "role": role,
        "captured_utc": _utc_now(),
        "status": "complete" if not errors else "incomplete",
        "harness_sha256": harness_sha256,
        "machine_proof": machine_proof,
        "artifacts": artifacts,
        "binaries": observed_binaries,
        "input_binaries_unchanged": not any(
            "binary changed" in error or "re-hash" in error for error in errors
        ),
    }
    if errors:
        manifest["errors"] = errors
    _atomic_write_json(destination_root / "manifest.json", manifest)
    return manifest, errors


def _tee_pipe(
    pipe: IO[str],
    local_stream: IO[str],
    shared_stream: IO[str],
    console: IO[str],
    errors: List[str],
    label: str,
) -> None:
    try:
        for raw in pipe:
            for destination in (local_stream, shared_stream, console):
                destination.write(raw)
                destination.flush()
    except (OSError, UnicodeError) as error:
        errors.append(f"{label} tee failed: {error}")
    finally:
        pipe.close()


def run_node(args: argparse.Namespace) -> int:
    session_dir = args.session_dir
    plan = load_plan(session_dir)
    role = args.role
    harness_sha256 = _harness_sha256()
    machine_proof = _local_machine_proof(plan)
    machine_id = args.machine_id or socket.getfqdn().strip().lower()
    if (
        not machine_id
        or len(machine_id) > 255
        or any(ord(character) < 0x20 for character in machine_id)
    ):
        raise HarnessFailure("machine id must contain 1-255 characters")
    for label, path in (
        ("node executable", args.node),
        ("EOS DLL", args.dll),
        ("local work root", args.local_work_root),
        ("profile directory", args.profile_dir),
    ):
        if _is_unc_path(path):
            raise HarnessFailure(f"{label} must be local to the role PC, not a UNC path")
    if not args.node.is_file():
        raise HarnessFailure(f"node executable does not exist: {args.node}")
    if not args.dll.is_file():
        raise HarnessFailure(f"EOS DLL does not exist: {args.dll}")
    binaries = {
        "node": _binary_metadata(args.node),
        "dll": _binary_metadata(args.dll),
    }

    local_session = args.local_work_root / plan["session_id"] / role
    local_session.mkdir(parents=True, exist_ok=False)
    logs_dir = local_session / "logs"
    logs_dir.mkdir()
    args.profile_dir.mkdir(parents=True, exist_ok=True)
    config_path = local_session / "eos_reimagined.json"
    first_port, last_port = plan["discovery_ports"]
    _atomic_write_json(
        config_path,
        {
            "instance_label": f"two-pc-{role}",
            "display_name": f"two-pc-{role}",
            "discovery_ports": [first_port, last_port],
            "enable_lan": True,
        },
    )

    claim = {
        "schema_version": SCHEMA_VERSION,
        "session_id": plan["session_id"],
        "role": role,
        "machine_id": machine_id,
        "machine_proof": machine_proof,
        "harness_sha256": harness_sha256,
        "binaries": binaries,
        "hostname": socket.gethostname(),
        "pid": os.getpid(),
        "started_utc": _utc_now(),
        "platform": sys.platform,
    }
    try:
        _exclusive_write_json(session_dir / "claims" / f"{role}.json", claim)
    except FileExistsError as error:
        raise HarnessFailure(f"the {role} role is already claimed in this session") from error

    shared_stdout_path = session_dir / "streams" / f"{role}.stdout.jsonl"
    shared_stderr_path = session_dir / "streams" / f"{role}.stderr.log"
    local_stdout_path = local_session / "stdout.jsonl"
    local_stderr_path = local_session / "stderr.log"
    for path in (shared_stdout_path, shared_stderr_path, local_stdout_path, local_stderr_path):
        if path.exists():
            raise HarnessFailure(f"refusing to overwrite stream: {path}")

    placeholders = {
        "host": (HOST_PLACEHOLDER_ID, CLIENT_PLACEHOLDER_ID),
        "client": (CLIENT_PLACEHOLDER_ID, HOST_PLACEHOLDER_ID),
    }
    user_id, peer_id = placeholders[role]
    timeouts = plan["timeouts_ms"]
    command = [
        str(args.node),
        "--dll",
        str(args.dll),
        "--role",
        role,
        "--user-id",
        user_id,
        "--peer-id",
        peer_id,
        "--lobby-id",
        plan["lobby_id_placeholder"],
        "--run-id",
        plan["run_id"],
        "--control-dir",
        str(session_dir / "control"),
        "--peer-timeout-ms",
        str(timeouts["peer"]),
        "--search-timeout-ms",
        str(timeouts["search"]),
        "--join-timeout-ms",
        str(timeouts["join"]),
        "--coordination-timeout-ms",
        str(timeouts["coordination"]),
    ]
    environment = os.environ.copy()
    environment.update(
        {
            "EOSR_CONFIG": str(config_path),
            "EOSR_DATA_DIR": str(args.profile_dir),
            "EOSR_RUN_DIR": str(logs_dir),
            "EOSR_TRACE": "lifecycle",
            "EOSR_DISCOVERY_PORTS": f"{first_port}-{last_port}",
            "EOSR_DISPLAY_NAME": f"two-pc-{role}",
            "EOSR_INSTANCE_LABEL": f"two-pc-{role}",
            "EOSR_ENABLE_LAN": "1",
        }
    )

    state_path = session_dir / "state" / f"{role}.json"
    process: Optional[subprocess.Popen[str]] = None
    tee_errors: List[str] = []
    exit_code = -1
    try:
        with (
            local_stdout_path.open("x", encoding="utf-8", newline="") as local_stdout,
            local_stderr_path.open("x", encoding="utf-8", newline="") as local_stderr,
            shared_stdout_path.open("x", encoding="utf-8", newline="") as shared_stdout,
            shared_stderr_path.open("x", encoding="utf-8", newline="") as shared_stderr,
        ):
            process = subprocess.Popen(
                command,
                cwd=str(local_session),
                env=environment,
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                encoding="utf-8",
                errors="replace",
                bufsize=1,
            )
            assert process.stdout is not None and process.stderr is not None
            claim["node_pid"] = process.pid
            _atomic_write_json(
                state_path,
                {
                    **claim,
                    "status": "running",
                    "node_pid": process.pid,
                    "updated_utc": _utc_now(),
                },
            )
            stdout_thread = threading.Thread(
                target=_tee_pipe,
                args=(
                    process.stdout,
                    local_stdout,
                    shared_stdout,
                    sys.stdout,
                    tee_errors,
                    "stdout",
                ),
            )
            stderr_thread = threading.Thread(
                target=_tee_pipe,
                args=(
                    process.stderr,
                    local_stderr,
                    shared_stderr,
                    sys.stderr,
                    tee_errors,
                    "stderr",
                ),
            )
            stdout_thread.start()
            stderr_thread.start()
            while process.poll() is None:
                if tee_errors:
                    process.terminate()
                    try:
                        process.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        process.kill()
                time.sleep(0.05)
            exit_code = process.wait()
            stdout_thread.join(timeout=5)
            stderr_thread.join(timeout=5)
            if stdout_thread.is_alive() or stderr_thread.is_alive():
                tee_errors.append("stdout/stderr tee did not reach EOF")
    except (OSError, subprocess.SubprocessError) as error:
        tee_errors.append(f"node launch/capture failed: {error}")
        if process is not None and process.poll() is None:
            process.kill()
            exit_code = process.wait()

    sources = {
        "config": config_path,
        "runtime": logs_dir / "runtime.json",
        "trace": logs_dir / "trace.jsonl",
        "stdout": local_stdout_path,
        "stderr": local_stderr_path,
    }
    try:
        manifest, evidence_errors = _capture_role_evidence(
            session_dir,
            role,
            sources,
            args.node,
            args.dll,
            binaries,
            harness_sha256,
            machine_proof,
        )
    except (OSError, HarnessFailure) as error:
        manifest = {"status": "incomplete"}
        evidence_errors = [f"evidence capture failed: {error}"]
    errors = tee_errors + evidence_errors
    status = "complete" if exit_code == 0 and not errors else "failed"
    final_state: Dict[str, Any] = {
        **claim,
        "status": status,
        "exit_code": exit_code,
        "evidence_status": manifest.get("status", "incomplete"),
        "updated_utc": _utc_now(),
    }
    if errors:
        final_state["errors"] = errors
    _atomic_write_json(state_path, final_state)
    print(json.dumps({"event": "run_node_finished", "role": role, "status": status}))
    return 0 if status == "complete" else 1


class JsonLineTail:
    """Incrementally read a single-writer shared JSONL file, preserving partial records."""

    def __init__(self, path: Path, role: str) -> None:
        self.path = path
        self.role = role
        self.offset = 0
        self.buffer = b""

    def poll(self) -> List[Dict[str, Any]]:
        if not self.path.is_file():
            return []
        try:
            with self.path.open("rb") as stream:
                stream.seek(self.offset)
                chunk = stream.read()
                self.offset = stream.tell()
        except OSError as error:
            raise HarnessFailure(f"could not tail {self.role} stream: {error}") from error
        if not chunk:
            return []
        self.buffer += chunk
        records: List[Dict[str, Any]] = []
        while b"\n" in self.buffer:
            raw, self.buffer = self.buffer.split(b"\n", 1)
            raw = raw.rstrip(b"\r")
            if not raw:
                continue
            try:
                value = json.loads(raw.decode("utf-8"))
            except (UnicodeDecodeError, json.JSONDecodeError) as error:
                raise HarnessFailure(f"{self.role} emitted invalid JSON Lines: {error}") from error
            if not isinstance(value, dict):
                raise HarnessFailure(f"{self.role} emitted a non-object JSON Lines record")
            records.append(value)
        return records


class Coordinator:
    def __init__(
        self,
        session_dir: Path,
        startup_timeout: float = 300.0,
        poll_interval: float = 0.05,
    ) -> None:
        self.session_dir = session_dir
        self.plan = load_plan(session_dir)
        self.startup_timeout = _validate_timeout(startup_timeout, "startup timeout")
        self.poll_interval = poll_interval
        self.events: Dict[str, List[Dict[str, Any]]] = {role: [] for role in ROLES}
        self.tails = {
            role: JsonLineTail(session_dir / "streams" / f"{role}.stdout.jsonl", role)
            for role in ROLES
        }
        self.host_user_id = ""
        self.client_user_id = ""
        self.lobby_id = ""

    def _pump(self) -> None:
        for role in ROLES:
            for event in self.tails[role].poll():
                if event.get("role") != role:
                    raise HarnessFailure(
                        f"{role} stream carried role={event.get('role')!r}"
                    )
                self.events[role].append(event)
                if event.get("event") == "error":
                    raise HarnessFailure(
                        f"{role} node error: {event.get('message', event)!r}"
                    )
            state_path = self.session_dir / "state" / f"{role}.json"
            if state_path.is_file():
                state = _read_json_object(state_path, f"{role} state")
                if state.get("status") == "failed":
                    raise HarnessFailure(f"{role} run-node failed: {state.get('errors', state)!r}")

    def _wait_event(
        self,
        role: str,
        predicate: Callable[[Dict[str, Any]], bool],
        timeout: float,
        description: str,
    ) -> Dict[str, Any]:
        deadline = time.monotonic() + timeout
        while True:
            self._pump()
            for event in self.events[role]:
                if predicate(event):
                    return event
            if time.monotonic() >= deadline:
                raise HarnessFailure(f"timeout waiting for {role}: {description}")
            time.sleep(self.poll_interval)

    @staticmethod
    def _matches(name: str, phase: Optional[str] = None) -> Callable[[Dict[str, Any]], bool]:
        return lambda event: event.get("event") == name and (
            phase is None or event.get("phase") == phase
        )

    def _publish_control(self, name: str, content: str = "ok\n") -> None:
        final = self.session_dir / "control" / name
        if final.exists():
            raise HarnessFailure(f"control file already exists: {name}")
        _atomic_write_text(final, content)

    def _wait_claims(self) -> Dict[str, Dict[str, Any]]:
        deadline = time.monotonic() + self.startup_timeout
        expected_harness = self.plan["machine_proof"]["harness_sha256"]
        while True:
            claims: Dict[str, Dict[str, Any]] = {}
            for role in ROLES:
                path = self.session_dir / "claims" / f"{role}.json"
                if path.is_file():
                    claim = _read_json_object(path, f"{role} claim")
                    if claim.get("role") != role or claim.get("session_id") != self.plan["session_id"]:
                        raise HarnessFailure(f"{role} claim does not match this session")
                    if not isinstance(claim.get("machine_id"), str) or not claim["machine_id"]:
                        raise HarnessFailure(f"{role} claim has no machine id")
                    claim_harness = claim.get("harness_sha256")
                    if (
                        not isinstance(claim_harness, str)
                        or SHA256_PATTERN.fullmatch(claim_harness) is None
                        or not hmac.compare_digest(claim_harness, expected_harness)
                    ):
                        raise HarnessFailure(f"{role} claim used a different harness build")
                    _validated_machine_proof(claim.get("machine_proof"), f"{role} claim")
                    binaries = claim.get("binaries")
                    if not isinstance(binaries, dict):
                        raise HarnessFailure(f"{role} claim has no binary provenance")
                    for name in ("node", "dll"):
                        _validated_binary_metadata(
                            binaries.get(name), f"{role} claim {name}"
                        )
                    claims[role] = claim
            if len(claims) == 2:
                if claims["host"]["machine_id"].casefold() == claims["client"][
                    "machine_id"
                ].casefold():
                    raise HarnessFailure(
                        "host and client must use distinct human-readable machine labels"
                    )
                host_proof = _validated_machine_proof(
                    claims["host"]["machine_proof"], "host claim"
                )
                client_proof = _validated_machine_proof(
                    claims["client"]["machine_proof"], "client claim"
                )
                if hmac.compare_digest(host_proof, client_proof):
                    raise HarnessFailure(
                        "host and client resolve to the same Windows installation proof"
                    )
                for name in ("node", "dll"):
                    host_binary = _validated_binary_metadata(
                        claims["host"]["binaries"][name], f"host claim {name}"
                    )
                    client_binary = _validated_binary_metadata(
                        claims["client"]["binaries"][name], f"client claim {name}"
                    )
                    if host_binary != client_binary:
                        raise HarnessFailure(
                            f"host and client claimed different {name} builds"
                        )
                return claims
            if time.monotonic() >= deadline:
                raise HarnessFailure("timeout waiting for host and client role claims")
            time.sleep(self.poll_interval)

    @staticmethod
    def _validate_user_id(role: str, event: Dict[str, Any]) -> str:
        value = event.get("user_id")
        if not isinstance(value, str) or PRODUCT_USER_ID_PATTERN.fullmatch(value) is None:
            raise HarnessFailure(f"{role} returned an invalid ProductUserId: {value!r}")
        return value

    def _validate_callback_contract(self) -> None:
        """Accept only the complete callback/notification transcripts enumerated by this emulator.

        The owner's successful lobby update has a fixed notification-before-completion order. The
        client's member-update broadcast and update operation response travel independently. Either
        may reach the emulator callback manager first, but the join prefix and every other event are
        fixed.
        """

        joined = {
            "event": "notify_member_status",
            "status": "joined",
            "target_user_id": self.client_user_id,
        }
        member_update = {
            "event": "notify_member_update",
            "target_user_id": self.client_user_id,
        }
        client_prefix = [
            joined,
            {"event": "callback_lobby_operation", "operation": "join"},
            {"event": "notify_lobby_update"},
        ]
        client_suffix = [
            {"event": "notify_lobby_update"},
            {"event": "callback_lobby_operation", "operation": "leave"},
        ]
        expected_variants: Dict[str, List[List[Dict[str, Any]]]] = {
            "host": [[
                {"event": "callback_lobby_operation", "operation": "create"},
                {"event": "notify_lobby_update"},
                {"event": "callback_lobby_operation", "operation": "update"},
                joined,
                {"event": "notify_lobby_update"},
                member_update,
                {"event": "notify_lobby_update"},
                {
                    "event": "notify_member_status",
                    "status": "left",
                    "target_user_id": self.client_user_id,
                },
                {"event": "notify_lobby_update"},
                {"event": "callback_lobby_operation", "operation": "destroy"},
            ]],
            "client": [
                client_prefix
                + [member_update, {"event": "callback_lobby_operation", "operation": "update"}]
                + client_suffix,
                client_prefix
                + [{"event": "callback_lobby_operation", "operation": "update"}, member_update]
                + client_suffix,
            ],
        }
        relevant = {
            "callback_lobby_operation",
            "notify_lobby_update",
            "notify_member_update",
            "notify_member_status",
        }
        for role, variants in expected_variants.items():
            actual = [event for event in self.events[role] if event.get("event") in relevant]
            expected_lengths = {len(variant) for variant in variants}
            if len(actual) not in expected_lengths:
                raise HarnessFailure(f"{role} callback/notification count mismatch: {actual!r}")
            for sequence, event in enumerate(actual, start=1):
                if event.get("sequence") != sequence:
                    raise HarnessFailure(f"{role} callback sequence is not contiguous")
                if event.get("lobby_id") != self.lobby_id:
                    raise HarnessFailure(f"{role} callback carried the wrong LobbyId")
                if (
                    event.get("event") == "callback_lobby_operation"
                    and event.get("result_code") != 0
                ):
                    raise HarnessFailure(f"{role} Lobby completion was not EOS_Success")
            if not any(
                all(
                    all(event.get(key) == value for key, value in contract.items())
                    for event, contract in zip(actual, variant)
                )
                for variant in variants
            ):
                raise HarnessFailure(
                    f"{role} callback/notification order or payload mismatch"
                )

    def _wait_final_evidence(self, claims: Dict[str, Dict[str, Any]]) -> Dict[str, Any]:
        timeout = self.plan["timeouts_ms"]["coordination"] / 1000.0
        deadline = time.monotonic() + timeout
        while True:
            complete = True
            states: Dict[str, Any] = {}
            for role in ROLES:
                path = self.session_dir / "state" / f"{role}.json"
                if not path.is_file():
                    complete = False
                    continue
                state = _read_json_object(path, f"{role} final state")
                states[role] = state
                if state.get("status") == "failed":
                    raise HarnessFailure(f"{role} run-node failed: {state.get('errors', state)!r}")
                if state.get("status") != "complete":
                    complete = False
            if complete:
                break
            if time.monotonic() >= deadline:
                raise HarnessFailure("timeout waiting for final run-node evidence")
            time.sleep(self.poll_interval)

        evidence: Dict[str, Any] = {}
        binary_hashes: Dict[str, Dict[str, str]] = {}
        for role in ROLES:
            state = states[role]
            if (
                state.get("exit_code") != 0
                or state.get("evidence_status") != "complete"
                or state.get("machine_id") != claims[role]["machine_id"]
                or state.get("machine_proof") != claims[role]["machine_proof"]
                or state.get("harness_sha256") != claims[role]["harness_sha256"]
                or state.get("binaries") != claims[role]["binaries"]
            ):
                raise HarnessFailure(f"{role} did not finish cleanly with complete evidence")
            root = self.session_dir / "evidence" / role
            manifest = _read_json_object(root / "manifest.json", f"{role} evidence manifest")
            if manifest.get("status") != "complete" or manifest.get("role") != role:
                raise HarnessFailure(f"{role} evidence manifest is incomplete")
            if (
                manifest.get("machine_proof") != claims[role]["machine_proof"]
                or manifest.get("harness_sha256") != claims[role]["harness_sha256"]
                or manifest.get("binaries") != claims[role]["binaries"]
                or manifest.get("input_binaries_unchanged") is not True
            ):
                raise HarnessFailure(
                    f"{role} evidence identity or binary binding does not match its claim"
                )
            artifacts = manifest.get("artifacts")
            if not isinstance(artifacts, dict):
                raise HarnessFailure(f"{role} evidence manifest has no artifacts")
            binaries = manifest.get("binaries")
            if not isinstance(binaries, dict):
                raise HarnessFailure(f"{role} evidence manifest has no binary hashes")
            binary_hashes[role] = {}
            for name in ("node", "dll"):
                binary = _validated_binary_metadata(
                    binaries.get(name), f"{role} evidence {name}"
                )
                binary_hashes[role][name] = binary["sha256"]
            for name in REQUIRED_EVIDENCE:
                entry = artifacts.get(name)
                if not isinstance(entry, dict) or not isinstance(entry.get("path"), str):
                    raise HarnessFailure(f"{role} evidence is missing {name}")
                relative = Path(entry["path"])
                if relative.is_absolute() or ".." in relative.parts:
                    raise HarnessFailure(f"{role} evidence path escapes its role directory")
                path = root / relative
                if (
                    not path.is_file()
                    or entry.get("bytes") != path.stat().st_size
                    or entry.get("sha256") != _sha256(path)
                ):
                    raise HarnessFailure(f"{role} {name} evidence failed integrity validation")
                if name in ("config", "runtime"):
                    _validate_json_file(path, f"{role} {name} evidence")
                elif name in ("trace", "stdout"):
                    _validate_json_lines(path, f"{role} {name} evidence")
            evidence[role] = manifest
        for name in ("node", "dll"):
            if binary_hashes["host"][name] != binary_hashes["client"][name]:
                raise HarnessFailure(f"host and client used different {name} builds")
        return evidence

    def execute(self) -> Dict[str, Any]:
        claims = self._wait_claims()
        join_timeout = self.plan["timeouts_ms"]["join"] / 1000.0
        peer_search_timeout = (
            self.plan["timeouts_ms"]["peer"] + self.plan["timeouts_ms"]["search"]
        ) / 1000.0

        host_ready = self._wait_event(
            "host", self._matches("ready"), self.startup_timeout, "stable host identity"
        )
        client_ready = self._wait_event(
            "client", self._matches("ready"), self.startup_timeout, "stable client identity"
        )
        self.host_user_id = self._validate_user_id("host", host_ready)
        self.client_user_id = self._validate_user_id("client", client_ready)
        if self.host_user_id == self.client_user_id:
            raise HarnessFailure("host and client resolved to the same ProductUserId")
        self._publish_control("host.peer-id", self.client_user_id + "\n")
        self._publish_control("client.peer-id", self.host_user_id + "\n")

        created = self._wait_event("host", self._matches("created"), join_timeout, "create")
        published = self._wait_event(
            "host", self._matches("published"), join_timeout, "published lobby"
        )
        self.lobby_id = published.get("lobby_id", "")
        if not self.lobby_id or created.get("lobby_id") != self.lobby_id:
            raise HarnessFailure("host create/publish returned an invalid or inconsistent LobbyId")
        if (
            published.get("attribute_key") != "build_id"
            or published.get("attribute_value") != self.plan["run_id"]
        ):
            raise HarnessFailure("host published the wrong build_id attribute")
        host_created = self._wait_event(
            "host", self._matches("members", "host_created"), join_timeout, "owner snapshot"
        )
        if host_created.get("lobby_id") != self.lobby_id or host_created.get("members") != [
            self.host_user_id
        ]:
            raise HarnessFailure("host create snapshot is not owner-only")

        discovered = self._wait_event(
            "client", self._matches("discovered"), peer_search_timeout, "discover"
        )
        expected_discovery = {
            "lobby_id": self.lobby_id,
            "owner_id": self.host_user_id,
            "max_members": 4,
            "available_slots": 3,
            "bucket_id": "gbx_internal",
            "attribute_key": "build_id",
            "attribute_value": self.plan["run_id"],
            "members": [],
        }
        for key, value in expected_discovery.items():
            if discovered.get(key) != value:
                raise HarnessFailure(f"discovered lobby {key} mismatch")

        expected_members = [self.host_user_id, self.client_user_id]
        joined: Dict[str, Dict[str, Any]] = {}
        for role in ROLES:
            joined[role] = self._wait_event(
                role, self._matches("members", "joined"), join_timeout, "exact-two join"
            )
            if (
                joined[role].get("lobby_id") != self.lobby_id
                or joined[role].get("members") != expected_members
            ):
                raise HarnessFailure(f"{role} did not report the same owner-first exact-two roster")

        for role in ROLES:
            attributes = self._wait_event(
                role, self._matches("member_attributes"), join_timeout, "member attributes"
            )
            private_present = role == "client"
            private_value = "eosr-private-local-v1" if private_present else ""
            if (
                attributes.get("lobby_id") != self.lobby_id
                or attributes.get("target_user_id") != self.client_user_id
                or attributes.get("public_present") is not True
                or attributes.get("public_value") != "1"
                or attributes.get("private_present") is not private_present
                or attributes.get("private_value") != private_value
            ):
                raise HarnessFailure(f"{role} member-attribute visibility mismatch")

        self._publish_control("leave.ok")
        left = self._wait_event("client", self._matches("left"), join_timeout, "client leave")
        after_leave = self._wait_event(
            "host", self._matches("members", "after_leave"), join_timeout, "member-left snapshot"
        )
        if left.get("lobby_id") != self.lobby_id or after_leave.get("members") != [
            self.host_user_id
        ]:
            raise HarnessFailure("leave did not restore the owner-only roster")

        self._publish_control("destroy.ok")
        destroyed = self._wait_event(
            "host", self._matches("destroyed"), join_timeout, "host destroy"
        )
        if destroyed.get("lobby_id") != self.lobby_id:
            raise HarnessFailure("destroy callback returned the wrong LobbyId")
        for role in ROLES:
            self._wait_event(role, self._matches("complete"), join_timeout, "clean completion")
        self._pump()
        self._validate_callback_contract()
        evidence = self._wait_final_evidence(claims)
        return {
            "schema_version": SCHEMA_VERSION,
            "protocol": PROTOCOL,
            "session_id": self.plan["session_id"],
            "status": "passed",
            "completed_utc": _utc_now(),
            "lobby_id": self.lobby_id,
            "run_id": self.plan["run_id"],
            "host_user_id": self.host_user_id,
            "client_user_id": self.client_user_id,
            "machines": {role: claims[role]["machine_id"] for role in ROLES},
            "machine_proofs": {role: claims[role]["machine_proof"] for role in ROLES},
            "harness_sha256": self.plan["machine_proof"]["harness_sha256"],
            "binaries": claims["host"]["binaries"],
            "evidence": {
                role: f"evidence/{role}/manifest.json" for role in evidence
            },
        }

    def abort(self) -> None:
        path = self.session_dir / "control" / "abort"
        if not path.exists():
            try:
                _atomic_write_text(path, "abort\n")
            except OSError:
                pass


def coordinate(args: argparse.Namespace) -> int:
    session_dir = args.session_dir
    plan = load_plan(session_dir)
    if (session_dir / "result.json").exists():
        raise HarnessFailure("this session already has a result; prepare a new session")
    claim = {
        "schema_version": SCHEMA_VERSION,
        "session_id": plan["session_id"],
        "role": "coordinator",
        "machine_id": socket.getfqdn().strip().lower(),
        "harness_sha256": _harness_sha256(),
        "pid": os.getpid(),
        "started_utc": _utc_now(),
    }
    try:
        _exclusive_write_json(session_dir / "claims" / "coordinator.json", claim)
    except FileExistsError as error:
        raise HarnessFailure("this session already has a coordinator") from error

    coordinator = Coordinator(session_dir, args.startup_timeout, args.poll_interval)
    print(json.dumps({"event": "coordinate_start", "session_id": plan["session_id"]}))
    try:
        result = coordinator.execute()
    except (HarnessFailure, OSError) as error:
        coordinator.abort()
        result = {
            "schema_version": SCHEMA_VERSION,
            "protocol": PROTOCOL,
            "session_id": plan["session_id"],
            "status": "failed",
            "completed_utc": _utc_now(),
            "error": str(error),
        }
        _atomic_write_json(session_dir / "result.json", result)
        print(json.dumps({"event": "coordinate_failed", "error": str(error)}), file=sys.stderr)
        return 1
    _atomic_write_json(session_dir / "result.json", result)
    print(json.dumps({"event": "coordinate_passed", **result}))
    return 0


def _add_session_argument(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--session-dir",
        required=True,
        type=Path,
        help=r"prepared shared session directory (normally a UNC path)",
    )


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    subparsers = parser.add_subparsers(dest="subcommand", required=True)

    prepare = subparsers.add_parser("prepare", help="create a new shared session")
    prepare.add_argument("--share-root", required=True, type=Path)
    prepare.add_argument("--session-id")
    prepare.add_argument("--discovery-ports", type=_parse_ports, default=DEFAULT_PORTS)
    prepare.add_argument("--peer-timeout", type=float, default=30.0)
    prepare.add_argument("--search-timeout", type=float, default=15.0)
    prepare.add_argument("--join-timeout", type=float, default=15.0)
    prepare.add_argument("--coordination-timeout", type=float, default=120.0)

    node = subparsers.add_parser("run-node", help="run one local role and stream evidence")
    _add_session_argument(node)
    node.add_argument("--role", required=True, choices=ROLES)
    node.add_argument("--node", required=True, type=Path, help="local lobby_node executable")
    node.add_argument("--dll", required=True, type=Path, help="local EOS emulator DLL")
    node.add_argument("--local-work-root", required=True, type=Path)
    node.add_argument("--profile-dir", required=True, type=Path)
    node.add_argument("--machine-id", help="stable distinct PC label (defaults to FQDN)")

    controller = subparsers.add_parser(
        "coordinate", help="tail both roles, validate the contract, and release controls"
    )
    _add_session_argument(controller)
    controller.add_argument("--startup-timeout", type=float, default=300.0)
    controller.add_argument("--poll-interval", type=float, default=0.05)
    return parser


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        if args.subcommand == "prepare":
            args.share_root = args.share_root.expanduser().resolve()
            session = prepare_session(
                args.share_root,
                args.session_id,
                args.discovery_ports,
                args.peer_timeout,
                args.search_timeout,
                args.join_timeout,
                args.coordination_timeout,
            )
            print(
                json.dumps(
                    {
                        "event": "session_prepared",
                        "status": "pending",
                        "session_dir": str(session),
                    }
                )
            )
            return 0
        if args.subcommand == "run-node":
            args.session_dir = args.session_dir.expanduser().resolve()
            args.node = args.node.expanduser().resolve()
            args.dll = args.dll.expanduser().resolve()
            args.local_work_root = args.local_work_root.expanduser().resolve()
            args.profile_dir = args.profile_dir.expanduser().resolve()
            return run_node(args)
        if args.subcommand == "coordinate":
            if args.poll_interval <= 0 or args.poll_interval > 5:
                raise HarnessFailure("poll interval must be in (0, 5]")
            args.session_dir = args.session_dir.expanduser().resolve()
            return coordinate(args)
        raise HarnessFailure(f"unknown subcommand: {args.subcommand}")
    except (HarnessFailure, OSError) as error:
        print(json.dumps({"event": "harness_error", "error": str(error)}), file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
