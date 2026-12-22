#!/usr/bin/env python3
"""Drive two standalone lobby_node processes through one complete local Lobby lifecycle.

The nodes emit JSON Lines on stdout. The controller validates their exact lobby/member snapshots
before atomically publishing control files, so teardown cannot race ahead of cross-process
verification. Host and client use separate persistent profile directories; their key-derived
ProductUserIds must stay distinct and stable across all process restarts in the suite.
"""

from __future__ import annotations

import argparse
import ctypes
import hashlib
import json
import os
from pathlib import Path
import queue
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import uuid
from typing import Any, Callable, Dict, List, Optional, Tuple


HOST_PLACEHOLDER_ID = "host-pending"
CLIENT_PLACEHOLDER_ID = "client-pending"
ARTIFACT_SCHEMA_VERSION = 1
SUITE_DIRECTORY_PREFIX = "lobby-e2e-"
ACTIVE_SUITE_MARKER = ".active-suite.json"
CREATING_SUITE_PREFIX = ".lobby-e2e-creating-"
DEFAULT_MAX_RETAINED_SUITES = 5
DEFAULT_MAX_RETAINED_RUNS = 10
DEFAULT_MAX_PROCESS_MEMORY_MIB = 512
DEFAULT_MEMORY_SAMPLE_INTERVAL_SECONDS = 0.05
MAX_RETAINED_MEMORY_SAMPLES = 4096
MIB = 1024 * 1024
MEMORY_EVIDENCE_SCOPE = (
    "Fresh-process lifecycle sampling only (one create/search/join/update/leave/destroy run per "
    "process); this does not establish a long-lived same-process multi-cycle memory plateau."
)


class ScenarioFailure(RuntimeError):
    pass


class _WindowsProcessMemoryReader:
    """Read current and OS-maintained peak working set through the Win32 process handle."""

    backend = "win32_get_process_memory_info"
    metric = "working_set_bytes"

    def __init__(self, pid: int) -> None:
        from ctypes import wintypes

        class ProcessMemoryCountersEx(ctypes.Structure):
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

        self._counter_type = ProcessMemoryCountersEx
        self._kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        self._psapi = ctypes.WinDLL("psapi", use_last_error=True)
        self._kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
        self._kernel32.OpenProcess.restype = wintypes.HANDLE
        self._kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
        self._kernel32.CloseHandle.restype = wintypes.BOOL
        self._kernel32.GetExitCodeProcess.argtypes = [
            wintypes.HANDLE,
            ctypes.POINTER(wintypes.DWORD),
        ]
        self._kernel32.GetExitCodeProcess.restype = wintypes.BOOL
        self._psapi.GetProcessMemoryInfo.argtypes = [
            wintypes.HANDLE,
            ctypes.POINTER(ProcessMemoryCountersEx),
            wintypes.DWORD,
        ]
        self._psapi.GetProcessMemoryInfo.restype = wintypes.BOOL

        # GetProcessMemoryInfo accepts limited-query access on supported Windows releases. Keep
        # the older full-query fallback for compatibility with unusual process policy settings.
        self._handle = None
        for access in (0x1000 | 0x0010, 0x0400 | 0x0010):
            handle = self._kernel32.OpenProcess(access, False, pid)
            if handle:
                self._handle = handle
                break
        if self._handle is None:
            error = ctypes.get_last_error()
            raise OSError(error, f"OpenProcess failed for child pid {pid}")

    def _is_alive(self) -> bool:
        from ctypes import wintypes

        exit_code = wintypes.DWORD()
        if not self._kernel32.GetExitCodeProcess(self._handle, ctypes.byref(exit_code)):
            return False
        return exit_code.value == 259  # STILL_ACTIVE

    def read(self) -> Optional[Tuple[int, int]]:
        counters = self._counter_type()
        counters.cb = ctypes.sizeof(counters)
        if not self._psapi.GetProcessMemoryInfo(
            self._handle, ctypes.byref(counters), counters.cb
        ):
            error = ctypes.get_last_error()
            if not self._is_alive():
                return None
            raise OSError(error, "GetProcessMemoryInfo failed for child process")
        current = int(counters.WorkingSetSize)
        peak = max(current, int(counters.PeakWorkingSetSize))
        return current, peak

    def close(self) -> None:
        if self._handle is not None:
            self._kernel32.CloseHandle(self._handle)
            self._handle = None


class _ProcStatusMemoryReader:
    """Portable-enough fallback for hosts exposing Linux-style /proc process counters."""

    backend = "proc_status"
    metric = "resident_set_bytes"

    def __init__(self, pid: int) -> None:
        self._status_path = Path("/proc") / str(pid) / "status"
        if not self._status_path.is_file():
            raise OSError(f"process memory counters are unavailable for child pid {pid}")

    def read(self) -> Optional[Tuple[int, int]]:
        try:
            lines = self._status_path.read_text(encoding="ascii").splitlines()
        except (FileNotFoundError, ProcessLookupError):
            return None
        values: Dict[str, int] = {}
        for line in lines:
            name, separator, remainder = line.partition(":")
            if not separator or name not in ("VmRSS", "VmHWM"):
                continue
            parts = remainder.split()
            if len(parts) != 2 or parts[1] != "kB":
                raise OSError(f"unexpected {name} format in proc status")
            values[name] = int(parts[0]) * 1024
        if "VmRSS" not in values:
            return None
        current = values["VmRSS"]
        return current, max(current, values.get("VmHWM", current))

    def close(self) -> None:
        pass


def _make_process_memory_reader(pid: int) -> Any:
    if sys.platform == "win32":
        return _WindowsProcessMemoryReader(pid)
    if Path("/proc").is_dir():
        return _ProcStatusMemoryReader(pid)
    raise OSError(
        "per-process resident-memory sampling requires Windows or a Linux-style /proc filesystem"
    )


class ProcessMemorySampler:
    """Bounded evidence collector for one child process's short scenario lifetime."""

    def __init__(
        self,
        pid: int,
        cap_bytes: int,
        interval_seconds: float,
        reader: Optional[Any] = None,
        scope: str = MEMORY_EVIDENCE_SCOPE,
    ) -> None:
        self.cap_bytes = cap_bytes
        self.interval_seconds = interval_seconds
        self.scope = scope
        self._reader = reader if reader is not None else _make_process_memory_reader(pid)
        self._started = time.monotonic()
        self._completed: Optional[float] = None
        self._lock = threading.Lock()
        self._sample_lock = threading.Lock()
        self._stop_event = threading.Event()
        self._thread: Optional[threading.Thread] = None
        self._samples: List[Dict[str, int]] = []
        self._sample_count = 0
        self._dropped_samples = 0
        self._peak_resident_bytes = 0
        self._limit_exceeded = False
        self._sampling_error: Optional[str] = None
        self._active_cycle: Optional[Dict[str, Any]] = None
        self._cycle_summaries: List[Dict[str, Any]] = []

    def start(self) -> None:
        if self._thread is not None:
            return
        if not self.sample_now():
            with self._lock:
                if self._sampling_error is None:
                    self._sampling_error = (
                        "child ended before its first resident-memory sample was captured"
                    )
            return
        self._thread = threading.Thread(
            target=self._run,
            name="lobby-node-memory-sampler",
            daemon=True,
        )
        self._thread.start()

    def _run(self) -> None:
        while not self._stop_event.wait(self.interval_seconds):
            if not self.sample_now():
                return

    def _sample_now_locked(self) -> bool:
        """Capture one reading while the caller owns ``_sample_lock``.

        Cycle boundaries also own that lock. Keeping the counter read and its attribution in one
        serialized region prevents a read that began before a boundary from being charged to the
        cycle on the other side of that boundary.
        """
        with self._lock:
            if self._completed is not None:
                return False
        # The controller must report sampler failures instead of silently losing this thread.
        try:
            reading = self._reader.read()
        except Exception as error:
            with self._lock:
                if self._sampling_error is None:
                    self._sampling_error = str(error)
            return False
        if reading is None:
            return False
        current, os_peak = reading
        if current < 0 or os_peak < 0:
            with self._lock:
                self._sampling_error = "process memory reader returned a negative byte count"
            return False
        os_peak = max(current, os_peak)
        sample = {
            "elapsed_ms": max(0, round((time.monotonic() - self._started) * 1000)),
            "resident_bytes": current,
            "os_peak_resident_bytes": os_peak,
        }
        with self._lock:
            self._sample_count += 1
            if len(self._samples) < MAX_RETAINED_MEMORY_SAMPLES:
                self._samples.append(sample)
            else:
                # Preserve initial coverage and the most recent lifecycle point while bounding the
                # manifest. Peak/cap tracking still considers every observation.
                self._samples[-1] = sample
                self._dropped_samples += 1
            self._peak_resident_bytes = max(self._peak_resident_bytes, os_peak)
            if self._peak_resident_bytes > self.cap_bytes:
                self._limit_exceeded = True
            if self._active_cycle is not None:
                active = self._active_cycle
                if active["sample_count"] == 0:
                    active["start_resident_bytes"] = current
                active["end_resident_bytes"] = current
                active["peak_observed_resident_bytes"] = max(
                    int(active["peak_observed_resident_bytes"]), current
                )
                active["lifetime_os_peak_resident_bytes_at_end"] = os_peak
                active["sample_count"] += 1
        return True

    def sample_now(self) -> bool:
        # Manual lifecycle checkpoints and the periodic sampler may otherwise enter platform
        # process-counter APIs concurrently.
        with self._sample_lock:
            return self._sample_now_locked()

    def begin_cycle(self, cycle: int) -> None:
        with self._sample_lock:
            with self._lock:
                if self._completed is not None:
                    raise RuntimeError("cannot begin a memory cycle after sampling stopped")
                if self._active_cycle is not None:
                    raise RuntimeError("a memory cycle is already active")
                self._active_cycle = {
                    "cycle": cycle,
                    "started_monotonic": time.monotonic(),
                    "sample_count": 0,
                    "start_resident_bytes": 0,
                    "end_resident_bytes": 0,
                    "peak_observed_resident_bytes": 0,
                    "lifetime_os_peak_resident_bytes_at_end": self._peak_resident_bytes,
                }
            if not self._sample_now_locked():
                raise RuntimeError("could not capture the cycle-start resident-memory sample")

    def end_cycle(self, cycle: int) -> Dict[str, Any]:
        with self._sample_lock:
            with self._lock:
                active = self._active_cycle
                if active is None or active.get("cycle") != cycle:
                    raise RuntimeError(f"memory cycle {cycle} is not active")
            if not self._sample_now_locked():
                raise RuntimeError("could not capture the cycle-end resident-memory sample")
            with self._lock:
                active = self._active_cycle
                if active is None or active.get("cycle") != cycle:
                    raise RuntimeError(f"memory cycle {cycle} changed while ending")
                completed = {
                    "cycle": cycle,
                    "metric": self._reader.metric,
                    "sample_interval_ms": round(self.interval_seconds * 1000),
                    "sample_count": int(active["sample_count"]),
                    "duration_ms": max(
                        0, round((time.monotonic() - active["started_monotonic"]) * 1000)
                    ),
                    "start_resident_bytes": int(active["start_resident_bytes"]),
                    "end_resident_bytes": int(active["end_resident_bytes"]),
                    # This uses sampled current working set/RSS, not the lifetime OS peak.
                    "peak_observed_resident_bytes": int(
                        active["peak_observed_resident_bytes"]
                    ),
                    "lifetime_os_peak_resident_bytes_at_end": int(
                        active["lifetime_os_peak_resident_bytes_at_end"]
                    ),
                    "cap_bytes": self.cap_bytes,
                    "cap_exceeded": self._limit_exceeded,
                }
                self._cycle_summaries.append(completed)
                self._active_cycle = None
                return dict(completed)

    def failure_message(self, role: str) -> Optional[str]:
        with self._lock:
            if self._sampling_error is not None:
                return f"{role} process memory sampling failed: {self._sampling_error}"
            if self._limit_exceeded:
                return (
                    f"{role} peak resident memory {self._peak_resident_bytes} bytes exceeded "
                    f"the per-process cap of {self.cap_bytes} bytes"
                )
        return None

    def stop(self) -> None:
        with self._lock:
            if self._completed is not None:
                return
        self._stop_event.set()
        if self._thread is not None:
            self._thread.join(timeout=max(1.0, self.interval_seconds * 4))
            if self._thread.is_alive():
                with self._lock:
                    self._sampling_error = "process memory sampler thread did not stop"
                # The worker may still own the platform counter handle inside read(). Closing that
                # handle here would race the in-flight call. Leave the sampler incomplete and let a
                # later stop retry after the reader returns.
                return
        with self._sample_lock:
            try:
                self._reader.close()
            except Exception as error:
                with self._lock:
                    if self._sampling_error is None:
                        self._sampling_error = f"process memory reader close failed: {error}"
            with self._lock:
                self._completed = time.monotonic()

    def evidence(self, include_samples: bool) -> Dict[str, Any]:
        with self._lock:
            result: Dict[str, Any] = {
                "scope": self.scope,
                "backend": self._reader.backend,
                "metric": self._reader.metric,
                "sample_interval_ms": round(self.interval_seconds * 1000),
                "sample_count": self._sample_count,
                "retained_sample_count": len(self._samples),
                "dropped_sample_count": self._dropped_samples,
                "peak_resident_bytes": self._peak_resident_bytes,
                "cap_bytes": self.cap_bytes,
                "cap_exceeded": self._limit_exceeded,
                "sampling_complete": self._completed is not None,
                "lifecycle_duration_ms": round(
                    ((self._completed or time.monotonic()) - self._started) * 1000
                ),
            }
            if self._sampling_error is not None:
                result["sampling_error"] = self._sampling_error
            if self._cycle_summaries:
                result["cycles"] = [dict(cycle) for cycle in self._cycle_summaries]
            if include_samples:
                result["samples"] = [dict(sample) for sample in self._samples]
                result["samples_retained"] = True
            return result


class NodeProcess:
    def __init__(
        self,
        role: str,
        command: List[str],
        cwd: Path,
        env: Dict[str, str],
        messages: "queue.Queue[Tuple[str, str, Any]]",
        memory_cap_bytes: int,
        memory_sample_interval_seconds: float,
        memory_scope: str = MEMORY_EVIDENCE_SCOPE,
    ) -> None:
        self.role = role
        self.command = command
        self.cwd = cwd
        self.messages = messages
        self.events: List[Dict[str, Any]] = []
        self.stdout_lines: List[str] = []
        self.stderr_lines: List[str] = []
        self.capture_complete = False
        self.process = subprocess.Popen(
            command,
            cwd=str(cwd),
            env=env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
            bufsize=1,
        )
        try:
            self.memory_sampler = ProcessMemorySampler(
                self.process.pid,
                memory_cap_bytes,
                memory_sample_interval_seconds,
                scope=memory_scope,
            )
        except OSError as error:
            # A missing counter backend invalidates this evidence run. Reap the just-created child
            # before surfacing the setup failure to the Scenario controller.
            self.process.terminate()
            try:
                self.process.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(timeout=3.0)
            for stream in (self.process.stdout, self.process.stderr):
                if stream is not None:
                    stream.close()
            raise ScenarioFailure(
                f"{role} process memory sampling setup failed: {error}"
            ) from error
        self.stdout_thread = threading.Thread(target=self._read_stdout, daemon=True)
        self.stderr_thread = threading.Thread(target=self._read_stderr, daemon=True)
        self.stdout_thread.start()
        self.stderr_thread.start()
        self.memory_sampler.start()

    def _read_stdout(self) -> None:
        assert self.process.stdout is not None
        for raw in self.process.stdout:
            line = raw.rstrip("\r\n")
            self.stdout_lines.append(line)
            try:
                decoded = json.loads(line)
                if not isinstance(decoded, dict):
                    raise ValueError("JSON status is not an object")
            except (json.JSONDecodeError, ValueError) as error:
                self.messages.put((self.role, "protocol_error", f"{error}: {line}"))
                continue
            self.messages.put((self.role, "event", decoded))
        self.messages.put((self.role, "stdout_closed", None))

    def _read_stderr(self) -> None:
        assert self.process.stderr is not None
        for raw in self.process.stderr:
            line = raw.rstrip("\r\n")
            self.stderr_lines.append(line)
            self.messages.put((self.role, "stderr", line))

    def poll(self) -> Optional[int]:
        return self.process.poll()

    def _join_readers(self, timeout_seconds: float) -> None:
        deadline = time.monotonic() + timeout_seconds
        for reader in (self.stdout_thread, self.stderr_thread):
            reader.join(timeout=max(0.0, deadline - time.monotonic()))
        self.capture_complete = not self.stdout_thread.is_alive() and not self.stderr_thread.is_alive()

    def stop(self, timeout_seconds: float) -> None:
        try:
            if self.process.poll() is None:
                self.process.terminate()
                try:
                    self.process.wait(timeout=timeout_seconds)
                except subprocess.TimeoutExpired:
                    self.process.kill()
                    self.process.wait(timeout=max(1.0, timeout_seconds))
        finally:
            try:
                self._join_readers(timeout_seconds)
            finally:
                # Abort cleanup must never wait on a periodic reader that already owns
                # _sample_lock. ProcessMemorySampler.stop has its own bounded thread join.
                self.memory_sampler.stop()

    def wait(self, timeout_seconds: float) -> int:
        try:
            result = self.process.wait(timeout=timeout_seconds)
            self._join_readers(timeout_seconds)
            return result
        finally:
            self.memory_sampler.stop()

    def memory_failure(self) -> Optional[str]:
        return self.memory_sampler.failure_message(self.role)

    def memory_evidence(self, include_samples: bool) -> Dict[str, Any]:
        return self.memory_sampler.evidence(include_samples)

    def begin_memory_cycle(self, cycle: int) -> None:
        try:
            self.memory_sampler.begin_cycle(cycle)
        except RuntimeError as error:
            raise ScenarioFailure(f"{self.role} process memory cycle start failed: {error}") from error

    def end_memory_cycle(self, cycle: int) -> Dict[str, Any]:
        try:
            return self.memory_sampler.end_cycle(cycle)
        except RuntimeError as error:
            raise ScenarioFailure(f"{self.role} process memory cycle end failed: {error}") from error

    def diagnostics(self) -> str:
        command = " ".join(repr(part) for part in self.command)
        stdout = "\n".join(self.stdout_lines) or "<empty>"
        stderr = "\n".join(self.stderr_lines) or "<empty>"
        return (
            f"[{self.role}] cwd={self.cwd}\n"
            f"[{self.role}] command={command}\n"
            f"[{self.role}] exit={self.process.poll()}\n"
            f"[{self.role}] process_memory="
            f"{json.dumps(self.memory_evidence(include_samples=False), sort_keys=True)}\n"
            f"[{self.role}] stdout:\n{stdout}\n"
            f"[{self.role}] stderr:\n{stderr}"
        )


class Scenario:
    def __init__(self, args: argparse.Namespace, run_number: int, directory: Path) -> None:
        self.args = args
        self.run_number = run_number
        self.directory = directory
        self.control_dir = directory / "control"
        self.messages: "queue.Queue[Tuple[str, str, Any]]" = queue.Queue()
        self.nodes: Dict[str, NodeProcess] = {}
        self.completed_roles: set[str] = set()
        self.closed_stdout_roles: set[str] = set()
        token = uuid.uuid4().hex[:16]
        self.run_id = f"run-{run_number:02d}-{token}"
        self.lobby_id = f"eosr-e2e-{run_number:02d}-{token}"
        self.host_user_id = ""
        self.client_user_id = ""

    def _write_config(self, role: str) -> Tuple[Path, Path]:
        instance_dir = self.directory / role
        (instance_dir / "logs").mkdir(parents=True, exist_ok=True)
        config_path = instance_dir / "eos_reimagined.json"
        config = {
            "instance_label": f"e2e-{role}",
            "display_name": f"e2e-{role}",
            "discovery_ports": [45940, 45949],
            "enable_lan": True,
        }
        config_path.write_text(json.dumps(config, indent=2) + "\n", encoding="utf-8")
        return instance_dir, config_path

    def _node_command(self, role: str, user_id: str, peer_id: str) -> List[str]:
        return [
            str(self.args.node),
            "--dll",
            str(self.args.dll),
            "--role",
            role,
            "--user-id",
            user_id,
            "--peer-id",
            peer_id,
            "--lobby-id",
            self.lobby_id,
            "--run-id",
            self.run_id,
            "--control-dir",
            str(self.control_dir),
            "--peer-timeout-ms",
            str(round(self.args.peer_timeout * 1000)),
            "--search-timeout-ms",
            str(round(self.args.search_timeout * 1000)),
            "--join-timeout-ms",
            str(round(self.args.join_timeout * 1000)),
            "--coordination-timeout-ms",
            str(round(self.args.coordination_timeout * 1000)),
        ]

    def start_node(self, role: str, user_id: str, peer_id: str) -> NodeProcess:
        instance_dir, config_path = self._write_config(role)
        environment = os.environ.copy()
        environment["EOSR_CONFIG"] = str(config_path)
        profile_dir = self.args.profile_root / role
        profile_dir.mkdir(parents=True, exist_ok=True)
        environment["EOSR_DATA_DIR"] = str(profile_dir)
        environment["EOSR_RUN_DIR"] = str(instance_dir / "logs")
        environment["EOSR_TRACE"] = "lifecycle"
        environment["EOSR_DISCOVERY_PORTS"] = "45940-45949"
        environment["EOSR_DISPLAY_NAME"] = f"e2e-{role}"
        environment["EOSR_INSTANCE_LABEL"] = f"e2e-{role}"
        environment["EOSR_ENABLE_LAN"] = "1"
        environment["PYTHONUNBUFFERED"] = "1"
        node = NodeProcess(
            role,
            self._node_command(role, user_id, peer_id),
            instance_dir,
            environment,
            self.messages,
            self.args.max_process_memory_bytes,
            self.args.memory_sample_interval,
            getattr(self.args, "memory_scope", MEMORY_EVIDENCE_SCOPE),
        )
        self.nodes[role] = node
        return node

    def _remember_event(self, role: str, event: Dict[str, Any]) -> None:
        if event.get("role") != role:
            raise ScenarioFailure(
                f"{role} emitted a status carrying role={event.get('role')!r}"
            )
        self.nodes[role].events.append(event)
        if event.get("event") == "error":
            raise ScenarioFailure(f"{role} node error: {event.get('message', event)!r}")
        if event.get("event") == "complete":
            self.completed_roles.add(role)

    def _check_unexpected_exit(self) -> None:
        for role, node in self.nodes.items():
            memory_failure = node.memory_failure()
            if memory_failure is not None:
                raise ScenarioFailure(memory_failure)
            code = node.poll()
            # stdout_closed is queued by the same reader after all preceding JSON events, so an
            # exited process is only unexpected once its final status has had a chance to arrive.
            if (
                code is not None
                and role in self.closed_stdout_roles
                and role not in self.completed_roles
            ):
                raise ScenarioFailure(f"{role} exited unexpectedly with code {code}")

    def wait_event(
        self,
        role: str,
        predicate: Callable[[Dict[str, Any]], bool],
        timeout_seconds: float,
        description: str,
    ) -> Dict[str, Any]:
        for existing in self.nodes[role].events:
            if predicate(existing):
                return existing

        deadline = time.monotonic() + timeout_seconds
        while True:
            self._check_unexpected_exit()
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise ScenarioFailure(f"timeout waiting for {role}: {description}")
            try:
                source, kind, payload = self.messages.get(timeout=min(remaining, 0.1))
            except queue.Empty:
                continue
            if kind == "protocol_error":
                raise ScenarioFailure(f"{source} emitted invalid JSON Lines status: {payload}")
            if kind == "stdout_closed":
                self.closed_stdout_roles.add(source)
                self._check_unexpected_exit()
                continue
            if kind == "event":
                assert isinstance(payload, dict)
                self._remember_event(source, payload)
                if source == role and predicate(payload):
                    return payload
            # stderr is retained for failure diagnostics; emulator logs must not corrupt stdout.

    def wait_all_events(
        self,
        requests: List[Tuple[str, Callable[[Dict[str, Any]], bool], str]],
        timeout_seconds: float,
    ) -> List[Dict[str, Any]]:
        deadline = time.monotonic() + timeout_seconds
        results: List[Dict[str, Any]] = []
        for role, predicate, description in requests:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise ScenarioFailure(f"timeout waiting for {description}")
            results.append(self.wait_event(role, predicate, remaining, description))
        return results

    def publish_control(self, name: str) -> None:
        temporary = self.control_dir / f".{name}.{uuid.uuid4().hex}.tmp"
        final = self.control_dir / name
        temporary.write_text("ok\n", encoding="ascii")
        os.replace(temporary, final)

    @staticmethod
    def _is_event(name: str, phase: Optional[str] = None) -> Callable[[Dict[str, Any]], bool]:
        def matches(event: Dict[str, Any]) -> bool:
            return event.get("event") == name and (
                phase is None or event.get("phase") == phase
            )

        return matches

    def _validate_ready(self, role: str, event: Dict[str, Any]) -> str:
        user_id = event.get("user_id")
        if (
            not isinstance(user_id, str)
            or len(user_id) != 32
            or any(character not in "0123456789abcdef" for character in user_id)
        ):
            raise ScenarioFailure(f"{role} returned an invalid ProductUserId: {user_id!r}")
        expected_user = self.args.expected_ids.get(role)
        if expected_user is None:
            self.args.expected_ids[role] = user_id
        elif user_id != expected_user:
            raise ScenarioFailure(
                f"stable {role} ProductUserId mismatch: {user_id!r} != {expected_user!r}"
            )
        return user_id

    def publish_peer_identity(self, role: str, peer_id: str) -> None:
        temporary = self.control_dir / f".{role}.peer-id.{uuid.uuid4().hex}.tmp"
        final = self.control_dir / f"{role}.peer-id"
        temporary.write_text(peer_id + "\n", encoding="ascii")
        os.replace(temporary, final)

    def _validate_joined(self, host: Dict[str, Any], client: Dict[str, Any]) -> None:
        expected = [self.host_user_id, self.client_user_id]
        for role, event in (("host", host), ("client", client)):
            if event.get("lobby_id") != self.lobby_id:
                raise ScenarioFailure(
                    f"{role} joined a different lobby: {event.get('lobby_id')!r}"
                )
            members = event.get("members")
            if members != expected:
                raise ScenarioFailure(
                    f"{role} did not preserve owner-first member enumeration: {members!r}"
                )
        if host.get("members") != client.get("members"):
            raise ScenarioFailure(
                f"host/client member order or contents differ: {host.get('members')!r} vs "
                f"{client.get('members')!r}"
            )

    def _validate_discovered(self, event: Dict[str, Any]) -> None:
        expected = {
            "lobby_id": self.lobby_id,
            "owner_id": self.host_user_id,
            "max_members": 4,
            "available_slots": 3,
            "bucket_id": "gbx_internal",
            "attribute_key": "build_id",
            "attribute_value": self.run_id,
        }
        for key, value in expected.items():
            if event.get(key) != value:
                raise ScenarioFailure(
                    f"discovered lobby {key} mismatch: {event.get(key)!r} != {value!r}"
                )

    def _validate_lobby_event_contract(self) -> None:
        """Require one complete SDK-harness callback/notification contract exactly once.

        The owner's successful lobby update has a fixed notification-before-completion order. A
        client's member-update broadcast and operation response travel independently before
        entering the emulator callback manager, so either may become ready first. Both full client
        orders are enumerated explicitly; every other reordering still fails. This oracle
        deliberately does not replace the official-game trace still needed for RoR2's own ordering.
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
            actual = [
                event for event in self.nodes[role].events if event.get("event") in relevant
            ]
            expected_lengths = {len(variant) for variant in variants}
            if len(actual) not in expected_lengths:
                raise ScenarioFailure(
                    f"{role} callback/notification count mismatch: {actual!r}"
                )
            for index, event in enumerate(actual, start=1):
                if event.get("sequence") != index:
                    raise ScenarioFailure(
                        f"{role} callback/notification sequence is not contiguous: {actual!r}"
                    )
                if event.get("lobby_id") != self.lobby_id:
                    raise ScenarioFailure(
                        f"{role} callback/notification carried wrong LobbyId: {event!r}"
                    )
                if event.get("event") == "callback_lobby_operation" and event.get(
                    "result_code"
                ) != 0:
                    raise ScenarioFailure(
                        f"{role} Lobby completion was not EOS_Success: {event!r}"
                    )
            if not any(
                all(
                    all(event.get(key) == value for key, value in contract.items())
                    for event, contract in zip(actual, variant)
                )
                for variant in variants
            ):
                raise ScenarioFailure(
                    f"{role} callback/notification order or payload mismatch: "
                    f"{actual!r} not in {variants!r}"
                )

    def _drain_terminal_messages(self) -> None:
        """Consume every status queued before the joined output readers reached EOF."""
        while True:
            try:
                source, kind, payload = self.messages.get_nowait()
            except queue.Empty:
                return
            if source not in self.nodes:
                raise ScenarioFailure(f"status arrived from unknown role {source!r}")
            if kind == "protocol_error":
                raise ScenarioFailure(
                    f"{source} emitted invalid JSON Lines status: {payload}"
                )
            if kind == "stdout_closed":
                self.closed_stdout_roles.add(source)
            elif kind == "event":
                if not isinstance(payload, dict):
                    raise ScenarioFailure(f"{source} emitted a non-object status")
                self._remember_event(source, payload)
            elif kind != "stderr":
                raise ScenarioFailure(f"{source} emitted unknown status kind {kind!r}")

    def _validate_terminal_output_contract(self) -> None:
        """Close the fresh-process oracle only after process exit and reader EOF."""
        self._drain_terminal_messages()
        for role, node in self.nodes.items():
            if node.poll() is None:
                raise ScenarioFailure(f"{role} process was still running at terminal validation")
            if not node.capture_complete or role not in self.closed_stdout_roles:
                raise ScenarioFailure(f"{role} terminal output did not reach EOF")

            ready = [event for event in node.events if event.get("event") == "ready"]
            complete = [event for event in node.events if event.get("event") == "complete"]
            if len(ready) != 1 or len(complete) != 1:
                raise ScenarioFailure(
                    f"{role} must emit exactly one ready and one complete status"
                )
            if node.events[-1] is not complete[0]:
                raise ScenarioFailure(f"{role} emitted a status after terminal completion")

            expected_user_id = (
                self.host_user_id if role == "host" else self.client_user_id
            )
            if ready[0].get("user_id") != expected_user_id:
                raise ScenarioFailure(f"{role} became ready with a different ProductUserId")
            if complete[0].get("user_id") != expected_user_id:
                raise ScenarioFailure(f"{role} completed with a different ProductUserId")

        # The first pass establishes the lifecycle before shutdown. This closing pass sees every
        # status captured through EOF, so a late or duplicate callback cannot escape the oracle.
        self._validate_lobby_event_contract()

    def execute(self) -> None:
        self.control_dir.mkdir(parents=True, exist_ok=True)
        self.start_node("host", HOST_PLACEHOLDER_ID, CLIENT_PLACEHOLDER_ID)
        self.start_node("client", CLIENT_PLACEHOLDER_ID, HOST_PLACEHOLDER_ID)
        host_ready, client_ready = self.wait_all_events(
            [
                ("host", self._is_event("ready"), "stable host identity"),
                ("client", self._is_event("ready"), "stable client identity"),
            ],
            self.args.join_timeout,
        )
        self.host_user_id = self._validate_ready("host", host_ready)
        self.client_user_id = self._validate_ready("client", client_ready)
        if self.host_user_id == self.client_user_id:
            raise ScenarioFailure("host and client resolved to the same ProductUserId")
        self.publish_peer_identity("host", self.client_user_id)
        self.publish_peer_identity("client", self.host_user_id)

        published = self.wait_event(
            "host", self._is_event("published"), self.args.join_timeout, "published host lobby"
        )
        allocated_lobby_id = published.get("lobby_id")
        if not isinstance(allocated_lobby_id, str) or not allocated_lobby_id:
            raise ScenarioFailure("host published an empty or invalid allocated lobby ID")
        self.lobby_id = allocated_lobby_id

        discovered = self.wait_event(
            "client",
            self._is_event("discovered"),
            self.args.peer_timeout + self.args.search_timeout,
            "LAN discovery and EOS_LobbySearch_Find result",
        )
        self._validate_discovered(discovered)

        host_joined, client_joined = self.wait_all_events(
            [
                ("host", self._is_event("members", "joined"), "host two-member snapshot"),
                ("client", self._is_event("members", "joined"), "client two-member snapshot"),
            ],
            self.args.join_timeout,
        )
        self._validate_joined(host_joined, client_joined)

        host_attributes, client_attributes = self.wait_all_events(
            [
                (
                    "host",
                    self._is_event("member_attributes"),
                    "host public-only client member attributes",
                ),
                (
                    "client",
                    self._is_event("member_attributes"),
                    "client public/private local member attributes",
                ),
            ],
            self.args.join_timeout,
        )
        # Match RoR2's public member attribute: player_count is the decimal local count. The
        # deterministic private value is written in the same UpdateLobby operation and must remain
        # visible only through the client's local details handle.
        expected_public = "1"
        expected_private = "eosr-private-local-v1"
        if (
            host_attributes.get("target_user_id") != self.client_user_id
            or host_attributes.get("public_present") is not True
            or host_attributes.get("public_value") != expected_public
            or host_attributes.get("private_present") is not False
            or host_attributes.get("private_value") != ""
        ):
            raise ScenarioFailure(
                "host exposed the client's private member attribute or lost its public value: "
                f"{host_attributes!r}"
            )
        if (
            client_attributes.get("target_user_id") != self.client_user_id
            or client_attributes.get("public_present") is not True
            or client_attributes.get("public_value") != expected_public
            or client_attributes.get("private_present") is not True
            or client_attributes.get("private_value") != expected_private
        ):
            raise ScenarioFailure(
                "client did not retain the public/private member attributes from its single "
                f"UpdateLobby operation: {client_attributes!r}"
            )

        # Neither node is permitted to leave until both public ABI snapshots match exactly.
        self.publish_control("leave.ok")
        client_left, host_after_leave = self.wait_all_events(
            [
                ("client", self._is_event("left"), "client leave callback/notification"),
                ("host", self._is_event("members", "after_leave"), "host member-left state"),
            ],
            self.args.join_timeout,
        )
        if client_left.get("lobby_id") != self.lobby_id:
            raise ScenarioFailure("client leave callback returned the wrong lobby ID")
        if host_after_leave.get("members") != [self.host_user_id]:
            raise ScenarioFailure(
                f"host retained the wrong members after leave: {host_after_leave.get('members')!r}"
            )

        self.publish_control("destroy.ok")
        destroyed = self.wait_event(
            "host", self._is_event("destroyed"), self.args.join_timeout, "host destroy callback"
        )
        if destroyed.get("lobby_id") != self.lobby_id:
            raise ScenarioFailure("destroy callback returned the wrong lobby ID")

        self.wait_all_events(
            [
                ("host", self._is_event("complete"), "host clean SDK shutdown"),
                ("client", self._is_event("complete"), "client clean SDK shutdown"),
            ],
            self.args.shutdown_timeout,
        )
        self._validate_lobby_event_contract()
        for role, node in self.nodes.items():
            try:
                code = node.wait(self.args.shutdown_timeout)
            except subprocess.TimeoutExpired as error:
                raise ScenarioFailure(f"{role} hung during clean process shutdown") from error
            if code != 0:
                raise ScenarioFailure(f"{role} exited with code {code} after completion")
            memory_failure = node.memory_failure()
            if memory_failure is not None:
                raise ScenarioFailure(memory_failure)

        # wait() joins both output readers. Only after both processes have exited and every reader
        # has reached EOF is it safe to close the exact-count oracle.
        self._validate_terminal_output_contract()

    def abort(self) -> List[str]:
        errors: List[str] = []
        try:
            self.publish_control("abort")
        except OSError as error:
            errors.append(f"could not publish abort control: {error}")
        for role, node in self.nodes.items():
            try:
                node.stop(self.args.shutdown_timeout)
            except Exception as error:
                errors.append(f"{role} abort cleanup failed: {error}")
        return errors

    def diagnostics(self) -> str:
        return "\n\n".join(node.diagnostics() for node in self.nodes.values())

    def process_memory_evidence(self, include_samples: bool) -> Dict[str, Any]:
        return {
            "scope": MEMORY_EVIDENCE_SCOPE,
            "roles": {
                role: node.memory_evidence(include_samples)
                for role, node in sorted(self.nodes.items())
            },
        }


def _utc_now() -> str:
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())


def _atomic_write_json(path: Path, value: Dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(f".{path.name}.{uuid.uuid4().hex}.tmp")
    temporary.write_text(
        json.dumps(value, indent=2, sort_keys=True) + "\n",
        encoding="utf-8",
    )
    os.replace(temporary, path)


def _write_lines(path: Path, lines: List[str]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    content = "".join(f"{line}\n" for line in lines)
    path.write_text(content, encoding="utf-8")


def _validate_json_object(path: Path, label: str) -> List[str]:
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        return [f"{label} is not valid JSON: {error}"]
    if not isinstance(value, dict):
        return [f"{label} is not a JSON object"]
    return []


def _validate_json_lines(path: Path, label: str) -> List[str]:
    errors: List[str] = []
    records = 0
    try:
        with path.open("r", encoding="utf-8") as stream:
            for line_number, raw in enumerate(stream, start=1):
                line = raw.strip()
                if not line:
                    continue
                records += 1
                try:
                    value = json.loads(line)
                except json.JSONDecodeError as error:
                    errors.append(f"{label} line {line_number} is not valid JSON: {error}")
                    continue
                if not isinstance(value, dict):
                    errors.append(f"{label} line {line_number} is not a JSON object")
    except OSError as error:
        return [f"could not read {label}: {error}"]
    if records == 0:
        errors.append(f"{label} contains no JSON records")
    return errors


def _artifact_metadata(path: Path, suite_root: Path) -> Dict[str, Any]:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        while True:
            chunk = stream.read(1024 * 1024)
            if not chunk:
                break
            digest.update(chunk)
    return {
        "path": path.relative_to(suite_root).as_posix(),
        "bytes": path.stat().st_size,
        "sha256": digest.hexdigest(),
    }


def _portable_file_metadata(path: Path) -> Dict[str, Any]:
    """Describe an evidence input without retaining a machine-specific absolute path."""

    digest = hashlib.sha256()
    byte_count = 0
    with path.open("rb") as stream:
        while True:
            chunk = stream.read(1024 * 1024)
            if not chunk:
                break
            byte_count += len(chunk)
            digest.update(chunk)
    return {
        "name": path.name,
        "bytes": byte_count,
        "sha256": digest.hexdigest(),
    }


def _python_provenance() -> Dict[str, str]:
    return {
        "implementation": sys.implementation.name,
        "version": ".".join(str(part) for part in sys.version_info[:3]),
    }


def capture_scenario_artifacts(
    scenario: Scenario, suite_root: Path
) -> Tuple[str, Dict[str, Any], List[str]]:
    """Copy the evidence allowlist out of the transient workspace.

    Profile keys, control files, commands, and absolute paths are deliberately excluded.
    """

    artifact_directory = suite_root / "runs" / f"run-{scenario.run_number:03d}"
    if artifact_directory.exists():
        shutil.rmtree(artifact_directory)
    artifact_directory.mkdir(parents=True, exist_ok=False)

    errors: List[str] = []
    roles: Dict[str, Any] = {}
    source_artifacts = {
        "config": Path("eos_reimagined.json"),
        "runtime": Path("logs") / "runtime.json",
        "trace": Path("logs") / "trace.jsonl",
    }
    for role in ("host", "client"):
        role_artifacts: Dict[str, Any] = {}
        roles[role] = role_artifacts
        source_role = scenario.directory / role
        destination_role = artifact_directory / role

        for name, relative_path in source_artifacts.items():
            source = source_role / relative_path
            destination = destination_role / relative_path
            if not source.is_file():
                errors.append(f"{role} {name} artifact is missing")
                continue
            try:
                destination.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(source, destination)
                role_artifacts[name] = _artifact_metadata(destination, suite_root)
            except OSError as error:
                errors.append(f"could not capture {role} {name} artifact: {error}")
                continue
            if name in ("config", "runtime"):
                errors.extend(_validate_json_object(destination, f"{role} {name}"))
            elif name == "trace":
                errors.extend(_validate_json_lines(destination, f"{role} trace"))

        node = scenario.nodes.get(role)
        if node is None:
            errors.append(f"{role} process was not started")
            continue
        if not node.capture_complete:
            errors.append(f"{role} stdout/stderr capture did not reach EOF")

        stdout_path = destination_role / "stdout.jsonl"
        stderr_path = destination_role / "stderr.log"
        try:
            _write_lines(stdout_path, node.stdout_lines)
            _write_lines(stderr_path, node.stderr_lines)
            role_artifacts["stdout"] = _artifact_metadata(stdout_path, suite_root)
            role_artifacts["stderr"] = _artifact_metadata(stderr_path, suite_root)
            errors.extend(_validate_json_lines(stdout_path, f"{role} stdout"))
        except OSError as error:
            errors.append(f"could not capture {role} stdout/stderr: {error}")

    return artifact_directory.relative_to(suite_root).as_posix(), roles, errors


def summarize_process_memory_runs(run_records: List[Dict[str, Any]]) -> Dict[str, Any]:
    """Aggregate bounded per-process observations without implying same-process soak evidence."""

    roles: Dict[str, Any] = {}
    for role in ("host", "client"):
        evidence_records: List[Dict[str, Any]] = []
        for record in run_records:
            process_memory = record.get("process_memory")
            if not isinstance(process_memory, dict):
                continue
            role_records = process_memory.get("roles")
            if not isinstance(role_records, dict):
                continue
            evidence = role_records.get(role)
            if isinstance(evidence, dict):
                evidence_records.append(evidence)
        if not evidence_records:
            continue
        roles[role] = {
            "process_count": len(evidence_records),
            "sample_count": sum(int(item.get("sample_count", 0)) for item in evidence_records),
            "peak_resident_bytes": max(
                int(item.get("peak_resident_bytes", 0)) for item in evidence_records
            ),
            "cap_bytes": max(int(item.get("cap_bytes", 0)) for item in evidence_records),
            "cap_exceeded": any(item.get("cap_exceeded") is True for item in evidence_records),
            "sampling_errors": sum(1 for item in evidence_records if "sampling_error" in item),
        }
    return {"scope": MEMORY_EVIDENCE_SCOPE, "roles": roles}


def prune_run_artifacts(
    suite_root: Path, run_records: List[Dict[str, Any]], max_retained_runs: int
) -> List[int]:
    retained = sorted(
        (record for record in run_records if record.get("artifacts_retained") is True),
        key=lambda record: int(record["run"]),
    )
    removed: List[int] = []
    for record in retained[:-max_retained_runs]:
        relative_directory = record.get("artifact_directory")
        if isinstance(relative_directory, str):
            directory = suite_root / Path(relative_directory)
            if directory.is_dir():
                shutil.rmtree(directory)
        removed.append(int(record["run"]))
        record["artifacts_retained"] = False
        record["artifact_directory"] = None
        record.pop("roles", None)
        process_memory = record.get("process_memory")
        if isinstance(process_memory, dict):
            memory_roles = process_memory.get("roles")
            if isinstance(memory_roles, dict):
                for evidence in memory_roles.values():
                    if isinstance(evidence, dict):
                        evidence.pop("samples", None)
                        evidence["samples_retained"] = False
    return removed


def prune_suite_artifacts(
    work_root: Path, current_suite: Path, max_retained_suites: int
) -> List[str]:
    candidates = sorted(
        path
        for path in work_root.iterdir()
        if path.is_dir() and path.name.startswith(SUITE_DIRECTORY_PREFIX)
    )
    current = current_suite.resolve()
    finalized: List[Path] = []
    removed: List[str] = []
    for candidate in candidates:
        if candidate.resolve() == current:
            finalized.append(candidate)
        elif (candidate / ACTIVE_SUITE_MARKER).is_file():
            # Another controller owns this suite. It may already have published a manifest but still
            # be updating latest.json, so it is not eligible for retention pruning yet.
            continue
        elif (candidate / "manifest.json").is_file():
            finalized.append(candidate)
        else:
            # Never guess that an unfinalized directory is abandoned: another controller may be in
            # the narrow startup window of an older harness version. New controllers publish their
            # active marker before the final suite name becomes visible.
            continue

    other_suites = sorted(
        (candidate for candidate in finalized if candidate.resolve() != current),
        key=lambda path: path.name,
        reverse=True,
    )
    keep = {current_suite.resolve()}
    keep.update(path.resolve() for path in other_suites[: max_retained_suites - 1])
    for candidate in finalized:
        if candidate.resolve() in keep:
            continue
        shutil.rmtree(candidate)
        removed.append(candidate.name)
    return sorted(removed)


def create_retained_suite_root(work_root: Path) -> Path:
    """Atomically publish a retained-suite directory that is marked active before it is visible."""

    timestamp = time.strftime("%Y%m%d-%H%M%S", time.gmtime())
    suffix = uuid.uuid4().hex[:8]
    root = work_root / f"{SUITE_DIRECTORY_PREFIX}{timestamp}-{suffix}"
    staging = work_root / f"{CREATING_SUITE_PREFIX}{timestamp}-{suffix}"
    staging.mkdir(parents=False, exist_ok=False)
    try:
        _atomic_write_json(
            staging / ACTIVE_SUITE_MARKER,
            {
                "schema_version": ARTIFACT_SCHEMA_VERSION,
                "pid": os.getpid(),
                "started_utc": _utc_now(),
            },
        )
        # Windows virus scanners and indexers can briefly retain the marker just after its atomic
        # replace, causing an otherwise valid directory rename to fail with sharing/access denied.
        # The unpublished staging name is safe to retry and remains invisible to retention logic.
        rename_deadline = time.monotonic() + 2.0
        while True:
            try:
                staging.rename(root)
                break
            except PermissionError:
                if time.monotonic() >= rename_deadline:
                    raise
                time.sleep(0.05)
    except OSError as error:
        try:
            if staging.exists():
                shutil.rmtree(staging)
        except OSError as cleanup_error:
            raise OSError(
                f"{error}; could not remove unpublished suite staging directory: {cleanup_error}"
            ) from error
        raise
    return root


def parse_args(argv: Optional[List[str]] = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--node", required=True, type=Path, help="built lobby_node executable")
    parser.add_argument("--dll", required=True, type=Path, help="built EOS shared library")
    parser.add_argument("--repeat", type=int, default=1, help="number of full scenarios (default: 1)")
    parser.add_argument(
        "--work-root",
        type=Path,
        help="parent for isolated suites and retained evidence (temporary by default)",
    )
    parser.add_argument("--peer-timeout", type=float, default=10.0)
    parser.add_argument("--search-timeout", type=float, default=5.0)
    parser.add_argument("--join-timeout", type=float, default=5.0)
    parser.add_argument("--shutdown-timeout", type=float, default=3.0)
    parser.add_argument("--coordination-timeout", type=float, default=30.0)
    parser.add_argument(
        "--max-process-memory-mib",
        type=int,
        default=DEFAULT_MAX_PROCESS_MEMORY_MIB,
        help=(
            "fail when either lobby_node exceeds this peak resident-memory cap in MiB "
            f"(default: {DEFAULT_MAX_PROCESS_MEMORY_MIB})"
        ),
    )
    parser.add_argument(
        "--memory-sample-interval-ms",
        type=int,
        default=round(DEFAULT_MEMORY_SAMPLE_INTERVAL_SECONDS * 1000),
        help="resident-memory sampling interval in milliseconds (default: 50)",
    )
    parser.add_argument(
        "--retain-artifacts",
        action="store_true",
        help="retain a sanitized manifest and bounded per-role evidence for successful suites",
    )
    parser.add_argument(
        "--max-retained-suites",
        type=int,
        default=DEFAULT_MAX_RETAINED_SUITES,
        help=f"maximum retained suites below --work-root (default: {DEFAULT_MAX_RETAINED_SUITES})",
    )
    parser.add_argument(
        "--max-retained-runs",
        type=int,
        default=DEFAULT_MAX_RETAINED_RUNS,
        help=f"maximum retained run artifact sets per suite (default: {DEFAULT_MAX_RETAINED_RUNS})",
    )
    parser.add_argument(
        "--keep-workdirs",
        dest="retain_artifacts",
        action="store_true",
        help=argparse.SUPPRESS,
    )
    args = parser.parse_args(argv)
    args.node = args.node.resolve()
    args.dll = args.dll.resolve()
    if not args.node.is_file():
        parser.error(f"--node does not exist: {args.node}")
    if not args.dll.is_file():
        parser.error(f"--dll does not exist: {args.dll}")
    if args.repeat < 1 or args.repeat > 1000:
        parser.error("--repeat must be between 1 and 1000")
    if args.max_retained_suites < 1 or args.max_retained_suites > 100:
        parser.error("--max-retained-suites must be between 1 and 100")
    if args.max_retained_runs < 1 or args.max_retained_runs > 1000:
        parser.error("--max-retained-runs must be between 1 and 1000")
    if args.max_process_memory_mib < 1 or args.max_process_memory_mib > 65536:
        parser.error("--max-process-memory-mib must be between 1 and 65536")
    if args.memory_sample_interval_ms < 10 or args.memory_sample_interval_ms > 10000:
        parser.error("--memory-sample-interval-ms must be between 10 and 10000")
    for name in (
        "peer_timeout",
        "search_timeout",
        "join_timeout",
        "shutdown_timeout",
        "coordination_timeout",
    ):
        value = getattr(args, name)
        if value <= 0 or value > 300:
            parser.error(f"--{name.replace('_', '-')} must be in (0, 300]")
    if args.work_root is not None:
        args.work_root = args.work_root.resolve()
        args.work_root.mkdir(parents=True, exist_ok=True)
    args.max_process_memory_bytes = args.max_process_memory_mib * MIB
    args.memory_sample_interval = args.memory_sample_interval_ms / 1000.0
    return args


def main(argv: Optional[List[str]] = None) -> int:
    args = parse_args(argv)
    input_binaries = {
        "lobby_node": _portable_file_metadata(args.node),
        "eos_dll": _portable_file_metadata(args.dll),
    }
    oracle_provenance = {
        "controller_scripts": {
            "fresh_process": _portable_file_metadata(Path(__file__).resolve()),
        },
        "python": _python_provenance(),
    }
    owned_root = args.work_root is None
    if owned_root:
        root = Path(tempfile.mkdtemp(prefix="eosr-lobby-e2e-"))
        active_suite_marker: Optional[Path] = None
    else:
        assert args.work_root is not None
        root = create_retained_suite_root(args.work_root)
        active_suite_marker = root / ACTIVE_SUITE_MARKER

    workspace_root = root / "workspace"
    args.profile_root = workspace_root / "profiles"
    args.expected_ids = {}
    manifest: Dict[str, Any] = {
        "schema_version": ARTIFACT_SCHEMA_VERSION,
        "suite_id": root.name,
        "status": "running",
        "started_utc": _utc_now(),
        "requested_runs": args.repeat,
        "input_binaries": input_binaries,
        "oracle_provenance": oracle_provenance,
        "retention": {
            "max_suites": args.max_retained_suites,
            "max_runs_per_suite": args.max_retained_runs,
        },
        "process_memory": {
            "scope": MEMORY_EVIDENCE_SCOPE,
            "per_process_cap_bytes": args.max_process_memory_bytes,
            "sample_interval_ms": args.memory_sample_interval_ms,
        },
        "runs": [],
    }
    print(
        json.dumps(
            {
                "event": "suite_start",
                "repeat": args.repeat,
                "work_root": str(root),
            }
        )
    )

    exit_code = 1
    failure_message: Optional[str] = None
    try:
        args.profile_root.mkdir(parents=True, exist_ok=False)
        for run_number in range(1, args.repeat + 1):
            run_directory = workspace_root / f"run-{run_number:03d}"
            run_directory.mkdir(parents=True, exist_ok=False)
            scenario = Scenario(args, run_number, run_directory)
            print(
                json.dumps(
                    {
                        "event": "run_start",
                        "run": run_number,
                        "lobby_id": scenario.lobby_id,
                        "directory": str(run_directory),
                    }
                )
            )
            run_failure: Optional[str] = None
            try:
                scenario.execute()
            except (ScenarioFailure, OSError, subprocess.SubprocessError) as error:
                abort_errors = scenario.abort()
                run_failure = str(error)
                if abort_errors:
                    run_failure += "; " + "; ".join(abort_errors)

            process_memory = scenario.process_memory_evidence(include_samples=True)

            try:
                artifact_directory, roles, artifact_errors = capture_scenario_artifacts(
                    scenario, root
                )
            except OSError as error:
                artifact_directory = f"runs/run-{run_number:03d}"
                roles = {}
                artifact_errors = [f"artifact capture failed: {error}"]
            if artifact_errors and run_failure is None:
                run_failure = "artifact validation failed: " + "; ".join(artifact_errors)

            run_record: Dict[str, Any] = {
                "run": run_number,
                "status": "failed" if run_failure is not None else "passed",
                "run_id": scenario.run_id,
                "lobby_id": scenario.lobby_id,
                "host_user_id": scenario.host_user_id,
                "client_user_id": scenario.client_user_id,
                "artifacts_retained": True,
                "artifact_directory": artifact_directory,
                "roles": roles,
                "process_memory": process_memory,
            }
            if artifact_errors:
                run_record["artifact_errors"] = artifact_errors
            if run_failure is not None:
                run_record["error"] = run_failure
            manifest["runs"].append(run_record)
            prune_run_artifacts(root, manifest["runs"], args.max_retained_runs)

            if run_directory.exists():
                shutil.rmtree(run_directory)
            if run_failure is not None:
                failure_message = run_failure
                print(
                    json.dumps(
                        {
                            "event": "run_failed",
                            "run": run_number,
                            "error": run_failure,
                            "directory": str(run_directory),
                            "process_memory": scenario.process_memory_evidence(
                                include_samples=False
                            ),
                        }
                    ),
                    file=sys.stderr,
                )
                print(scenario.diagnostics(), file=sys.stderr)
                break

            print(
                json.dumps(
                    {
                        "event": "run_passed",
                        "run": run_number,
                        "host_user_id": scenario.host_user_id,
                        "client_user_id": scenario.client_user_id,
                        "process_memory": scenario.process_memory_evidence(
                            include_samples=False
                        ),
                    }
                )
            )
        else:
            exit_code = 0
            manifest["status"] = "passed"
    except (ScenarioFailure, OSError, subprocess.SubprocessError) as error:
        failure_message = str(error)
        manifest["status"] = "failed"
    finally:
        if workspace_root.exists():
            try:
                shutil.rmtree(workspace_root)
            except OSError as error:
                cleanup_failure = f"could not remove transient e2e workspace: {error}"
                failure_message = (
                    f"{failure_message}; {cleanup_failure}"
                    if failure_message is not None
                    else cleanup_failure
                )
                exit_code = 1
                manifest["status"] = "failed"

    if exit_code != 0:
        manifest["status"] = "failed"
    manifest["completed_utc"] = _utc_now()
    manifest["completed_runs"] = len(manifest["runs"])
    manifest["retained_runs"] = sum(
        1 for record in manifest["runs"] if record.get("artifacts_retained") is True
    )
    manifest["identities"] = {
        role: args.expected_ids[role]
        for role in ("host", "client")
        if role in args.expected_ids
    }
    manifest["process_memory"]["summary"] = summarize_process_memory_runs(manifest["runs"])
    if failure_message is not None:
        manifest["error"] = failure_message

    retain_suite = args.retain_artifacts or exit_code != 0
    manifest_path = root / "manifest.json"
    if retain_suite:
        try:
            _atomic_write_json(manifest_path, manifest)
            if args.work_root is not None:
                prune_suite_artifacts(args.work_root, root, args.max_retained_suites)
                _atomic_write_json(
                    args.work_root / "latest.json",
                    {
                        "schema_version": ARTIFACT_SCHEMA_VERSION,
                        "suite_id": root.name,
                        "manifest": f"{root.name}/manifest.json",
                        "status": manifest["status"],
                        "completed_utc": manifest["completed_utc"],
                    },
                )
            if active_suite_marker is not None:
                active_suite_marker.unlink()
        except OSError as error:
            exit_code = 1
            failure_message = f"could not retain bounded e2e evidence: {error}"
            manifest["status"] = "failed"
            manifest["error"] = failure_message
            try:
                _atomic_write_json(manifest_path, manifest)
                if active_suite_marker is not None and active_suite_marker.exists():
                    active_suite_marker.unlink()
            except OSError:
                pass
    else:
        try:
            shutil.rmtree(root)
        except OSError as error:
            exit_code = 1
            retain_suite = True
            failure_message = f"could not remove transient e2e suite: {error}"
            manifest["status"] = "failed"
            manifest["error"] = failure_message
            try:
                _atomic_write_json(manifest_path, manifest)
                if active_suite_marker is not None and active_suite_marker.exists():
                    active_suite_marker.unlink()
            except OSError:
                pass

    if exit_code == 0:
        result: Dict[str, Any] = {
            "event": "suite_passed",
            "runs": args.repeat,
            "host_user_id": args.expected_ids["host"],
            "client_user_id": args.expected_ids["client"],
            "process_memory": manifest["process_memory"]["summary"],
        }
        if retain_suite:
            result["artifact_manifest"] = str(manifest_path)
        print(json.dumps(result))
    else:
        result = {
            "event": "suite_failed",
            "runs": len(manifest["runs"]),
            "error": failure_message or "unknown suite failure",
            "process_memory": manifest["process_memory"]["summary"],
        }
        if retain_suite and manifest_path.is_file():
            result["artifact_manifest"] = str(manifest_path)
        print(json.dumps(result), file=sys.stderr)
    return exit_code


if __name__ == "__main__":
    raise SystemExit(main())
