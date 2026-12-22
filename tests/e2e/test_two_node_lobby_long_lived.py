#!/usr/bin/env python3
"""Drive one host/client process pair through repeated Lobby cycles on one SDK lifetime.

Unlike test_two_node_lobby.py's --repeat mode, this controller never replaces either child between
cycles. Both nodes initialize, create one platform, log in, and register notifications once; every
cycle then creates, discovers, joins, updates, leaves, and destroys a fresh Lobby before final SDK
shutdown. Cycle-scoped controls and event predicates prevent stale evidence from satisfying a later
cycle.
"""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import queue
import shutil
import subprocess
import sys
import tempfile
import time
import uuid
from typing import Any, Callable, Dict, List, Optional

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_two_node_lobby as base  # noqa: E402


LONG_LIVED_MEMORY_SCOPE = (
    "One host and one client process, each retaining one EOS initialization, platform, login, and "
    "notification set across repeated create/search/join/update/leave/destroy cycles. Per-cycle "
    "peaks use sampled current working set/RSS; OS peak fields remain process-lifetime high-water "
    "marks."
)
EOS_NOT_FOUND_RESULT_CODE = 18


class LongLivedScenario(base.Scenario):
    def __init__(self, args: argparse.Namespace, directory: Path) -> None:
        super().__init__(args, 1, directory)
        self.requested_cycles = args.cycles
        self.cycle_records: List[Dict[str, Any]] = []
        self.seen_lobby_ids: set[str] = set()
        self.initial_pids: Dict[str, int] = {}
        self.memory_plateau: Dict[str, Dict[str, Any]] = {}

    def _node_command(self, role: str, user_id: str, peer_id: str) -> List[str]:
        command = super()._node_command(role, user_id, peer_id)
        command.extend(["--cycle-count", str(self.requested_cycles)])
        return command

    @staticmethod
    def cycle_run_id(base_run_id: str, cycle: int) -> str:
        return f"{base_run_id}-c{cycle:04d}"

    @staticmethod
    def cycle_control(cycle: int, action: str) -> str:
        return f"cycle-{cycle:04d}.{action}"

    @staticmethod
    def cycle_event(
        cycle: int, name: str, phase: Optional[str] = None
    ) -> Callable[[Dict[str, Any]], bool]:
        def matches(event: Dict[str, Any]) -> bool:
            return (
                event.get("cycle") == cycle
                and event.get("event") == name
                and (phase is None or event.get("phase") == phase)
            )

        return matches

    def _validate_cycle_ready(
        self, cycle: int, run_id: str, events: List[Dict[str, Any]]
    ) -> None:
        for role, event in zip(("host", "client"), events):
            if event.get("cycle_run_id") != run_id:
                raise base.ScenarioFailure(
                    f"{role} cycle {cycle} run id mismatch: {event!r}"
                )

    def _validate_discovered_cycle(
        self, event: Dict[str, Any], run_id: str, lobby_id: str
    ) -> None:
        expected = {
            "lobby_id": lobby_id,
            "owner_id": self.host_user_id,
            "max_members": 4,
            "available_slots": 3,
            "bucket_id": "gbx_internal",
            "attribute_key": "build_id",
            "attribute_value": run_id,
        }
        for key, value in expected.items():
            if event.get(key) != value:
                raise base.ScenarioFailure(
                    f"cycle discovery {key} mismatch: {event.get(key)!r} != {value!r}"
                )

    def _validate_cycle_contract(self, cycle: int, lobby_id: str) -> Dict[str, int]:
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
        variants: Dict[str, List[List[Dict[str, Any]]]] = {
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
        counts: Dict[str, int] = {}
        for role, role_variants in variants.items():
            actual = [
                event
                for event in self.nodes[role].events
                if event.get("cycle") == cycle and event.get("event") in relevant
            ]
            counts[role] = len(actual)
            expected_lengths = {len(expected) for expected in role_variants}
            if len(actual) not in expected_lengths:
                raise base.ScenarioFailure(
                    f"{role} cycle {cycle} callback/notification count mismatch: {actual!r}"
                )
            for index, event in enumerate(actual, start=1):
                if event.get("sequence") != index:
                    raise base.ScenarioFailure(
                        f"{role} cycle {cycle} sequence is not contiguous: {actual!r}"
                    )
                if event.get("lobby_id") != lobby_id:
                    raise base.ScenarioFailure(
                        f"{role} cycle {cycle} event carried the wrong LobbyId: {event!r}"
                    )
                if (
                    event.get("event") == "callback_lobby_operation"
                    and event.get("result_code") != 0
                ):
                    raise base.ScenarioFailure(
                        f"{role} cycle {cycle} completion was not EOS_Success: {event!r}"
                    )
            if not any(
                all(
                    all(event.get(key) == value for key, value in contract.items())
                    for event, contract in zip(actual, expected)
                )
                for expected in role_variants
            ):
                raise base.ScenarioFailure(
                    f"{role} cycle {cycle} order or payload mismatch: {actual!r}"
                )
        return counts

    def _execute_cycle(self, cycle: int, run_id: str) -> Dict[str, Any]:
        self.publish_control(self.cycle_control(cycle, "start.ok"))
        published = self.wait_event(
            "host",
            self.cycle_event(cycle, "published"),
            self.args.join_timeout,
            f"cycle {cycle} published host lobby",
        )
        lobby_id = published.get("lobby_id")
        if (
            not isinstance(lobby_id, str)
            or len(lobby_id) != 32
            or any(character not in "0123456789abcdef" for character in lobby_id)
        ):
            raise base.ScenarioFailure(
                f"cycle {cycle} host returned an invalid allocated LobbyId: {lobby_id!r}"
            )
        if lobby_id in self.seen_lobby_ids:
            raise base.ScenarioFailure(f"cycle {cycle} reused LobbyId {lobby_id!r}")
        self.seen_lobby_ids.add(lobby_id)
        self.lobby_id = lobby_id

        discovered = self.wait_event(
            "client",
            self.cycle_event(cycle, "discovered"),
            self.args.peer_timeout + self.args.search_timeout,
            f"cycle {cycle} LAN discovery",
        )
        self._validate_discovered_cycle(discovered, run_id, lobby_id)

        host_joined, client_joined = self.wait_all_events(
            [
                (
                    "host",
                    self.cycle_event(cycle, "members", "joined"),
                    f"cycle {cycle} host joined snapshot",
                ),
                (
                    "client",
                    self.cycle_event(cycle, "members", "joined"),
                    f"cycle {cycle} client joined snapshot",
                ),
            ],
            self.args.join_timeout,
        )
        self._validate_joined(host_joined, client_joined)

        host_attributes, client_attributes = self.wait_all_events(
            [
                (
                    "host",
                    self.cycle_event(cycle, "member_attributes"),
                    f"cycle {cycle} host member attributes",
                ),
                (
                    "client",
                    self.cycle_event(cycle, "member_attributes"),
                    f"cycle {cycle} client member attributes",
                ),
            ],
            self.args.join_timeout,
        )
        expected_private = "eosr-private-local-v1"
        for role, event in (("host", host_attributes), ("client", client_attributes)):
            private_present = role == "client"
            private_value = expected_private if private_present else ""
            if (
                event.get("target_user_id") != self.client_user_id
                or event.get("public_present") is not True
                or event.get("public_value") != "1"
                or event.get("private_present") is not private_present
                or event.get("private_value") != private_value
            ):
                raise base.ScenarioFailure(
                    f"{role} cycle {cycle} member-attribute visibility mismatch: {event!r}"
                )

        self.publish_control(self.cycle_control(cycle, "leave.ok"))
        client_left, host_after_leave = self.wait_all_events(
            [
                (
                    "client",
                    self.cycle_event(cycle, "left"),
                    f"cycle {cycle} client leave",
                ),
                (
                    "host",
                    self.cycle_event(cycle, "members", "after_leave"),
                    f"cycle {cycle} host after-leave snapshot",
                ),
            ],
            self.args.join_timeout,
        )
        if client_left.get("lobby_id") != lobby_id:
            raise base.ScenarioFailure(f"cycle {cycle} leave returned the wrong LobbyId")
        if host_after_leave.get("members") != [self.host_user_id]:
            raise base.ScenarioFailure(
                f"cycle {cycle} host retained the wrong members after leave"
            )

        self.publish_control(self.cycle_control(cycle, "destroy.ok"))
        destroyed = self.wait_event(
            "host",
            self.cycle_event(cycle, "destroyed"),
            self.args.join_timeout,
            f"cycle {cycle} host destroy",
        )
        if destroyed.get("lobby_id") != lobby_id:
            raise base.ScenarioFailure(f"cycle {cycle} destroy returned the wrong LobbyId")

        completed = self.wait_all_events(
            [
                (
                    "host",
                    self.cycle_event(cycle, "cycle_complete"),
                    f"cycle {cycle} host absence proof",
                ),
                (
                    "client",
                    self.cycle_event(cycle, "cycle_complete"),
                    f"cycle {cycle} client absence proof",
                ),
            ],
            self.args.join_timeout,
        )
        for role, event in zip(("host", "client"), completed):
            if (
                event.get("lobby_id") != lobby_id
                or event.get("cycle_run_id") != run_id
                or event.get("lobby_absent") is not True
                or event.get("copy_details_result_code") != EOS_NOT_FOUND_RESULT_CODE
            ):
                raise base.ScenarioFailure(
                    f"{role} cycle {cycle} did not prove EOS_NotFound/null after teardown: {event!r}"
                )

        counts = self._validate_cycle_contract(cycle, lobby_id)
        return {
            "cycle": cycle,
            "run_id": run_id,
            "lobby_id": lobby_id,
            "status": "passed",
            "lobby_absent_after_teardown": {"host": True, "client": True},
            "copy_details_result_code": EOS_NOT_FOUND_RESULT_CODE,
            "callback_notification_counts": counts,
        }

    def _validate_global_contract(self) -> None:
        expected_cycles = list(range(1, self.requested_cycles + 1))
        for role, node in self.nodes.items():
            ready = [event for event in node.events if event.get("event") == "ready"]
            complete = [event for event in node.events if event.get("event") == "complete"]
            cycle_ready = [
                event.get("cycle")
                for event in node.events
                if event.get("event") == "cycle_ready"
            ]
            cycle_complete = [
                event.get("cycle")
                for event in node.events
                if event.get("event") == "cycle_complete"
            ]
            if len(ready) != 1 or len(complete) != 1:
                raise base.ScenarioFailure(
                    f"{role} must initialize/login and complete exactly once"
                )
            if complete[0].get("user_id") != (
                self.host_user_id if role == "host" else self.client_user_id
            ):
                raise base.ScenarioFailure(f"{role} completed with a different ProductUserId")
            if cycle_ready != expected_cycles or cycle_complete != expected_cycles:
                raise base.ScenarioFailure(
                    f"{role} cycle boundaries mismatch: ready={cycle_ready!r}, "
                    f"complete={cycle_complete!r}"
                )
            if node.process.pid != self.initial_pids[role]:
                raise base.ScenarioFailure(f"{role} process identity changed during the run")

        # Re-run every exact callback/notification contract only after both nodes have emitted their
        # final completion. A cycle-local check cannot see an event that arrives while the node is
        # waiting at its advance gate; this closing pass makes any late or duplicate event fail the
        # suite instead of leaving it stranded in an already-validated cycle.
        if len(self.cycle_records) != self.requested_cycles:
            raise base.ScenarioFailure(
                f"recorded {len(self.cycle_records)} of {self.requested_cycles} cycles"
            )
        for cycle, record in enumerate(self.cycle_records, start=1):
            if record.get("cycle") != cycle or not isinstance(record.get("lobby_id"), str):
                raise base.ScenarioFailure(
                    f"cycle record order or LobbyId is invalid: {record!r}"
                )
            final_counts = self._validate_cycle_contract(cycle, record["lobby_id"])
            if final_counts != record.get("callback_notification_counts"):
                raise base.ScenarioFailure(
                    f"cycle {cycle} callback/notification counts changed after its gate"
                )

        self._validate_memory_plateau()

    def _validate_memory_plateau(self) -> None:
        summaries: Dict[str, Dict[str, Any]] = {}
        for role, node in self.nodes.items():
            cycles = node.memory_evidence(False).get("cycles", [])
            if len(cycles) != self.requested_cycles:
                raise base.ScenarioFailure(
                    f"{role} retained {len(cycles)} of {self.requested_cycles} memory intervals"
                )
            cycle_numbers = [cycle.get("cycle") for cycle in cycles]
            expected_cycle_numbers = list(range(1, self.requested_cycles + 1))
            if cycle_numbers != expected_cycle_numbers:
                raise base.ScenarioFailure(
                    f"{role} memory intervals are missing, duplicated, or out of order"
                )
            post_warmup = [
                cycle
                for cycle in cycles
                if cycle.get("cycle", 0) > self.args.memory_warmup_cycles
            ]
            ends = [cycle.get("end_resident_bytes") for cycle in post_warmup]
            if len(ends) < 2 or any(not isinstance(value, int) or value < 0 for value in ends):
                raise base.ScenarioFailure(
                    f"{role} has insufficient post-warm-up resident-memory evidence"
                )
            minimum = min(ends)
            maximum = max(ends)
            observed_range = maximum - minimum
            summary = {
                "warmup_cycles": self.args.memory_warmup_cycles,
                "observed_cycles": len(ends),
                "first_cycle": int(post_warmup[0]["cycle"]),
                "last_cycle": int(post_warmup[-1]["cycle"]),
                "minimum_end_resident_bytes": minimum,
                "maximum_end_resident_bytes": maximum,
                "end_resident_range_bytes": observed_range,
                "net_end_resident_change_bytes": ends[-1] - ends[0],
                "maximum_allowed_range_bytes": self.args.max_post_warmup_range_bytes,
            }
            summaries[role] = summary
            if observed_range > self.args.max_post_warmup_range_bytes:
                self.memory_plateau = summaries
                raise base.ScenarioFailure(
                    f"{role} post-warm-up end resident-memory range {observed_range} bytes "
                    f"exceeded {self.args.max_post_warmup_range_bytes} bytes"
                )
        self.memory_plateau = summaries

    def _drain_terminal_messages(self) -> None:
        """Consume every status queued before the joined stdout readers reached EOF."""
        while True:
            try:
                source, kind, payload = self.messages.get_nowait()
            except queue.Empty:
                return
            if source not in self.nodes:
                raise base.ScenarioFailure(f"status arrived from unknown role {source!r}")
            if kind == "protocol_error":
                raise base.ScenarioFailure(
                    f"{source} emitted invalid JSON Lines status: {payload}"
                )
            if kind == "stdout_closed":
                self.closed_stdout_roles.add(source)
            elif kind == "event":
                if not isinstance(payload, dict):
                    raise base.ScenarioFailure(f"{source} emitted a non-object status")
                self._remember_event(source, payload)
            elif kind != "stderr":
                raise base.ScenarioFailure(f"{source} emitted unknown status kind {kind!r}")

    def execute(self) -> None:
        self.control_dir.mkdir(parents=True, exist_ok=True)
        self.start_node("host", base.HOST_PLACEHOLDER_ID, base.CLIENT_PLACEHOLDER_ID)
        self.start_node("client", base.CLIENT_PLACEHOLDER_ID, base.HOST_PLACEHOLDER_ID)
        self.initial_pids = {
            role: node.process.pid for role, node in sorted(self.nodes.items())
        }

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
            raise base.ScenarioFailure("host and client resolved to the same ProductUserId")
        self.publish_peer_identity("host", self.client_user_id)
        self.publish_peer_identity("client", self.host_user_id)

        for cycle in range(1, self.requested_cycles + 1):
            run_id = self.cycle_run_id(self.run_id, cycle)
            ready = self.wait_all_events(
                [
                    (
                        "host",
                        self.cycle_event(cycle, "cycle_ready"),
                        f"cycle {cycle} host ready",
                    ),
                    (
                        "client",
                        self.cycle_event(cycle, "cycle_ready"),
                        f"cycle {cycle} client ready",
                    ),
                ],
                self.args.join_timeout,
            )
            self._validate_cycle_ready(cycle, run_id, ready)
            for node in self.nodes.values():
                node.begin_memory_cycle(cycle)
            record = self._execute_cycle(cycle, run_id)
            record["process_memory"] = {
                "scope": LONG_LIVED_MEMORY_SCOPE,
                "roles": {
                    role: node.end_memory_cycle(cycle)
                    for role, node in sorted(self.nodes.items())
                },
            }
            self._check_unexpected_exit()
            self.cycle_records.append(record)
            self.publish_control(self.cycle_control(cycle, "advance.ok"))

        completed = self.wait_all_events(
            [
                ("host", self._is_event("complete"), "host final SDK shutdown"),
                ("client", self._is_event("complete"), "client final SDK shutdown"),
            ],
            self.args.shutdown_timeout,
        )
        for role, event in zip(("host", "client"), completed):
            if "cycle" in event:
                raise base.ScenarioFailure(f"{role} emitted a cycle-scoped final completion")

        for role, node in self.nodes.items():
            try:
                code = node.wait(self.args.shutdown_timeout)
            except Exception as error:
                raise base.ScenarioFailure(
                    f"{role} hung during final process shutdown: {error}"
                ) from error
            if code != 0:
                raise base.ScenarioFailure(f"{role} exited with code {code}")
            memory_failure = node.memory_failure()
            if memory_failure is not None:
                raise base.ScenarioFailure(memory_failure)

        # wait() joins both capture threads. Only after EOF is it safe to drain the queue and assert
        # exact counts: an event emitted after the first `complete` must not escape the oracle.
        self._drain_terminal_messages()
        for role, node in self.nodes.items():
            if not node.capture_complete or role not in self.closed_stdout_roles:
                raise base.ScenarioFailure(f"{role} terminal output did not reach EOF")
        self._validate_global_contract()

    def process_memory_evidence(self, include_samples: bool) -> Dict[str, Any]:
        return {
            "scope": LONG_LIVED_MEMORY_SCOPE,
            "roles": {
                role: node.memory_evidence(include_samples)
                for role, node in sorted(self.nodes.items())
            },
        }


def parse_args(argv: Optional[List[str]] = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--node", required=True, type=Path)
    parser.add_argument("--dll", required=True, type=Path)
    parser.add_argument("--cycles", type=int, default=40)
    parser.add_argument("--work-root", type=Path)
    parser.add_argument("--retain-artifacts", action="store_true")
    parser.add_argument("--max-retained-suites", type=int, default=base.DEFAULT_MAX_RETAINED_SUITES)
    parser.add_argument("--peer-timeout", type=float, default=10.0)
    parser.add_argument("--search-timeout", type=float, default=5.0)
    parser.add_argument("--join-timeout", type=float, default=5.0)
    parser.add_argument("--shutdown-timeout", type=float, default=5.0)
    parser.add_argument("--coordination-timeout", type=float, default=30.0)
    parser.add_argument(
        "--max-process-memory-mib",
        type=int,
        default=base.DEFAULT_MAX_PROCESS_MEMORY_MIB,
    )
    parser.add_argument(
        "--memory-sample-interval-ms",
        type=int,
        default=round(base.DEFAULT_MEMORY_SAMPLE_INTERVAL_SECONDS * 1000),
    )
    parser.add_argument(
        "--memory-warmup-cycles",
        type=int,
        help="cycles excluded before evaluating the end-resident-memory range (default: min(32, cycles-2))",
    )
    parser.add_argument(
        "--max-post-warmup-range-mib",
        type=int,
        default=16,
        help="maximum allowed max-minus-min end resident memory after warm-up",
    )
    args = parser.parse_args(argv)
    args.node = args.node.resolve()
    args.dll = args.dll.resolve()
    if not args.node.is_file():
        parser.error(f"--node does not exist: {args.node}")
    if not args.dll.is_file():
        parser.error(f"--dll does not exist: {args.dll}")
    if args.cycles < 2 or args.cycles > 1000:
        parser.error("--cycles must be between 2 and 1000")
    if args.max_retained_suites < 1 or args.max_retained_suites > 100:
        parser.error("--max-retained-suites must be between 1 and 100")
    if args.max_process_memory_mib < 1 or args.max_process_memory_mib > 65536:
        parser.error("--max-process-memory-mib must be between 1 and 65536")
    if args.memory_sample_interval_ms < 10 or args.memory_sample_interval_ms > 10000:
        parser.error("--memory-sample-interval-ms must be between 10 and 10000")
    if args.memory_warmup_cycles is None:
        args.memory_warmup_cycles = min(32, args.cycles - 2)
    if args.memory_warmup_cycles < 0 or args.memory_warmup_cycles > args.cycles - 2:
        parser.error("--memory-warmup-cycles must leave at least two measured cycles")
    if args.max_post_warmup_range_mib < 1 or args.max_post_warmup_range_mib > 1024:
        parser.error("--max-post-warmup-range-mib must be between 1 and 1024")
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
    args.max_process_memory_bytes = args.max_process_memory_mib * base.MIB
    args.max_post_warmup_range_bytes = args.max_post_warmup_range_mib * base.MIB
    args.memory_sample_interval = args.memory_sample_interval_ms / 1000.0
    args.memory_scope = LONG_LIVED_MEMORY_SCOPE
    return args


def main(argv: Optional[List[str]] = None) -> int:
    args = parse_args(argv)
    input_binaries = {
        "lobby_node": base._portable_file_metadata(args.node),
        "eos_dll": base._portable_file_metadata(args.dll),
    }
    oracle_provenance = {
        "controller_scripts": {
            "long_lived": base._portable_file_metadata(Path(__file__).resolve()),
            "fresh_process_base": base._portable_file_metadata(
                Path(base.__file__).resolve()
            ),
        },
        "python": base._python_provenance(),
    }
    owned_root = args.work_root is None
    if owned_root:
        root = Path(tempfile.mkdtemp(prefix="eosr-lobby-long-lived-"))
        active_marker: Optional[Path] = None
    else:
        assert args.work_root is not None
        root = base.create_retained_suite_root(args.work_root)
        active_marker = root / base.ACTIVE_SUITE_MARKER

    workspace = root / "workspace"
    args.profile_root = workspace / "profiles"
    args.expected_ids = {}
    scenario = LongLivedScenario(args, workspace / "process-pair")
    started_utc = base._utc_now()
    failure: Optional[str] = None
    status = "failed"

    def record_failure(message: str) -> None:
        nonlocal failure, status
        failure = f"{failure}; {message}" if failure is not None else message
        status = "failed"

    try:
        args.profile_root.mkdir(parents=True, exist_ok=False)
        scenario.directory.mkdir(parents=True, exist_ok=False)
        scenario.execute()
        status = "passed"
    except (base.ScenarioFailure, OSError, subprocess.SubprocessError) as error:
        record_failure(str(error))
        for abort_error in scenario.abort():
            record_failure(abort_error)

    process_memory = scenario.process_memory_evidence(include_samples=True)
    try:
        artifact_directory, roles, artifact_errors = base.capture_scenario_artifacts(
            scenario, root
        )
    except OSError as error:
        artifact_directory = "runs/run-001"
        roles = {}
        artifact_errors = [f"artifact capture failed: {error}"]
    if artifact_errors:
        record_failure("artifact validation failed: " + "; ".join(artifact_errors))

    if workspace.exists():
        try:
            shutil.rmtree(workspace)
        except OSError as error:
            record_failure(f"could not remove transient workspace: {error}")

    manifest: Dict[str, Any] = {
        "schema_version": base.ARTIFACT_SCHEMA_VERSION,
        "mode": "same_process_multi_cycle",
        "suite_id": root.name,
        "status": status,
        "started_utc": started_utc,
        "completed_utc": base._utc_now(),
        "requested_cycles": args.cycles,
        "completed_cycles": len(scenario.cycle_records),
        "input_binaries": input_binaries,
        "oracle_provenance": oracle_provenance,
        "identities": {
            "host": scenario.host_user_id,
            "client": scenario.client_user_id,
        },
        "processes": {
            role: {"pid": pid, "same_process_for_all_cycles": True}
            for role, pid in sorted(scenario.initial_pids.items())
        },
        "cycles": scenario.cycle_records,
        "process_memory": process_memory,
        "memory_plateau": scenario.memory_plateau,
        "artifact_directory": artifact_directory,
        "roles": roles,
        "artifact_errors": artifact_errors,
    }
    if failure is not None:
        manifest["error"] = failure

    retain = args.retain_artifacts or status != "passed"
    manifest_path = root / "manifest.json"
    if retain:
        try:
            base._atomic_write_json(manifest_path, manifest)
            if args.work_root is not None:
                base.prune_suite_artifacts(args.work_root, root, args.max_retained_suites)
                base._atomic_write_json(
                    args.work_root / "latest.json",
                    {
                        "schema_version": base.ARTIFACT_SCHEMA_VERSION,
                        "suite_id": root.name,
                        "manifest": f"{root.name}/manifest.json",
                        "status": manifest["status"],
                        "completed_utc": manifest["completed_utc"],
                    },
                )
            if active_marker is not None and active_marker.exists():
                active_marker.unlink()
        except OSError as error:
            record_failure(f"could not retain bounded long-lived e2e evidence: {error}")
            manifest["status"] = status
            manifest["error"] = failure
            manifest["completed_utc"] = base._utc_now()
            # Keep each recovery action independent so one disk/share failure does not prevent a
            # best-effort marker cleanup or leave latest.json claiming that this suite passed.
            recovery_manifest_written = False
            try:
                base._atomic_write_json(manifest_path, manifest)
                recovery_manifest_written = manifest_path.is_file()
            except OSError:
                pass
            if args.work_root is not None and recovery_manifest_written:
                try:
                    base._atomic_write_json(
                        args.work_root / "latest.json",
                        {
                            "schema_version": base.ARTIFACT_SCHEMA_VERSION,
                            "suite_id": root.name,
                            "manifest": f"{root.name}/manifest.json",
                            "status": "failed",
                            "completed_utc": manifest["completed_utc"],
                        },
                    )
                except OSError:
                    pass
            if (
                recovery_manifest_written
                and active_marker is not None
                and active_marker.exists()
            ):
                try:
                    active_marker.unlink()
                except OSError:
                    pass
    else:
        try:
            shutil.rmtree(root)
        except OSError as error:
            retain = True
            record_failure(f"could not remove transient long-lived e2e suite: {error}")
            manifest["status"] = status
            manifest["error"] = failure
            manifest["completed_utc"] = base._utc_now()
            try:
                base._atomic_write_json(manifest_path, manifest)
            except OSError:
                pass
            if active_marker is not None and active_marker.exists():
                try:
                    active_marker.unlink()
                except OSError:
                    pass

    if status == "passed":
        result = {
            "event": "long_lived_suite_passed",
            "cycles": args.cycles,
            "processes": manifest["processes"],
            "host_user_id": scenario.host_user_id,
            "client_user_id": scenario.client_user_id,
            "process_memory": {
                role: {
                    "peak_resident_bytes": evidence.get("peak_resident_bytes"),
                    "cycle_count": len(evidence.get("cycles", [])),
                }
                for role, evidence in process_memory.get("roles", {}).items()
            },
            "memory_plateau": manifest["memory_plateau"],
        }
        if retain:
            result["artifact_manifest"] = str(manifest_path)
        print(json.dumps(result, sort_keys=True))
        return 0

    print(
        json.dumps(
            {
                "event": "long_lived_suite_failed",
                "cycles_completed": len(scenario.cycle_records),
                "error": failure or manifest.get("error", "unknown failure"),
                "artifact_manifest": str(manifest_path) if manifest_path.is_file() else None,
            },
            sort_keys=True,
        ),
        file=sys.stderr,
    )
    print(scenario.diagnostics(), file=sys.stderr)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
