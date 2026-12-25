#!/usr/bin/env python3
"""Focused unit tests for the same-process Lobby controller and memory intervals."""

from __future__ import annotations

from contextlib import redirect_stdout
import hashlib
import io
import json
from pathlib import Path
import queue
import tempfile
from types import SimpleNamespace
import sys
import threading
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_two_node_lobby as base  # noqa: E402
import test_two_node_lobby_long_lived as long_lived  # noqa: E402


class FakeMemoryReader:
    backend = "fake"
    metric = "working_set_bytes"

    def __init__(self, readings: list[tuple[int, int]]) -> None:
        self.readings = list(readings)
        self.closed = False

    def read(self) -> tuple[int, int] | None:
        if not self.readings:
            return None
        return self.readings.pop(0)

    def close(self) -> None:
        self.closed = True


class BlockingMemoryReader(FakeMemoryReader):
    def __init__(self, readings: list[tuple[int, int]], blocked_read: int) -> None:
        super().__init__(readings)
        self.blocked_read = blocked_read
        self.read_count = 0
        self.entered = threading.Event()
        self.release = threading.Event()

    def read(self) -> tuple[int, int] | None:
        read_index = self.read_count
        self.read_count += 1
        if read_index == self.blocked_read:
            self.entered.set()
            if not self.release.wait(timeout=2.0):
                raise TimeoutError("test memory read was not released")
        return super().read()


class FakeMemoryNode:
    def __init__(self, end_resident_bytes: list[int]) -> None:
        self.cycles = [
            {"cycle": cycle, "end_resident_bytes": value}
            for cycle, value in enumerate(end_resident_bytes, start=1)
        ]

    def memory_evidence(self, include_samples: bool) -> dict:
        del include_samples
        return {"cycles": self.cycles}


class FakeStopNode:
    def __init__(self, failure: BaseException | None = None) -> None:
        self.failure = failure
        self.calls: list[float] = []

    def stop(self, timeout_seconds: float) -> None:
        self.calls.append(timeout_seconds)
        if self.failure is not None:
            raise self.failure


class FakeProcess:
    def __init__(self) -> None:
        self.terminated = False
        self.wait_calls: list[float] = []

    def poll(self) -> int | None:
        return 0 if self.terminated else None

    def terminate(self) -> None:
        self.terminated = True

    def wait(self, timeout: float) -> int:
        self.wait_calls.append(timeout)
        return 0

    def kill(self) -> None:
        self.terminated = True


def operation(cycle: int, sequence: int, lobby_id: str, name: str) -> dict:
    return {
        "event": "callback_lobby_operation",
        "cycle": cycle,
        "sequence": sequence,
        "lobby_id": lobby_id,
        "operation": name,
        "result_code": 0,
    }


def notification(
    cycle: int, sequence: int, lobby_id: str, name: str, **fields: object
) -> dict:
    value = {
        "event": name,
        "cycle": cycle,
        "sequence": sequence,
        "lobby_id": lobby_id,
    }
    value.update(fields)
    return value


class MemoryCycleTests(unittest.TestCase):
    def test_cycle_uses_current_resident_peak_and_labels_lifetime_peak_separately(self) -> None:
        reader = FakeMemoryReader([(100, 100), (120, 120), (110, 150)])
        sampler = base.ProcessMemorySampler(
            0,
            1024,
            1.0,
            reader=reader,
            scope=long_lived.LONG_LIVED_MEMORY_SCOPE,
        )
        sampler.begin_cycle(7)
        self.assertTrue(sampler.sample_now())
        summary = sampler.end_cycle(7)
        sampler.stop()

        self.assertEqual(summary["start_resident_bytes"], 100)
        self.assertEqual(summary["end_resident_bytes"], 110)
        self.assertEqual(summary["peak_observed_resident_bytes"], 120)
        self.assertEqual(summary["lifetime_os_peak_resident_bytes_at_end"], 150)
        self.assertEqual(summary["sample_count"], 3)
        evidence = sampler.evidence(include_samples=False)
        self.assertEqual(evidence["scope"], long_lived.LONG_LIVED_MEMORY_SCOPE)
        self.assertEqual(evidence["cycles"], [summary])
        self.assertTrue(reader.closed)

    def test_cycle_intervals_cannot_overlap_or_end_out_of_order(self) -> None:
        sampler = base.ProcessMemorySampler(
            0,
            1024,
            1.0,
            reader=FakeMemoryReader([(10, 10), (11, 11)]),
        )
        sampler.begin_cycle(1)
        with self.assertRaisesRegex(RuntimeError, "already active"):
            sampler.begin_cycle(2)
        with self.assertRaisesRegex(RuntimeError, "not active"):
            sampler.end_cycle(2)
        sampler.end_cycle(1)
        sampler.stop()

    def test_inflight_pre_cycle_sample_cannot_cross_the_start_boundary(self) -> None:
        reader = BlockingMemoryReader([(10, 10), (20, 20), (30, 30)], blocked_read=0)
        sampler = base.ProcessMemorySampler(0, 1024, 1.0, reader=reader)
        errors: list[BaseException] = []
        sample_results: list[bool] = []

        def sample() -> None:
            try:
                sample_results.append(sampler.sample_now())
            except BaseException as error:  # pragma: no cover - collected across the test thread
                errors.append(error)

        def begin() -> None:
            try:
                sampler.begin_cycle(1)
            except BaseException as error:  # pragma: no cover - collected across the test thread
                errors.append(error)

        sample_thread = threading.Thread(target=sample)
        begin_thread = threading.Thread(target=begin)
        sample_thread.start()
        self.assertTrue(reader.entered.wait(timeout=1.0))
        begin_thread.start()
        begin_thread.join(timeout=0.05)
        self.assertTrue(begin_thread.is_alive())
        reader.release.set()
        sample_thread.join(timeout=1.0)
        begin_thread.join(timeout=1.0)

        self.assertFalse(sample_thread.is_alive())
        self.assertFalse(begin_thread.is_alive())
        self.assertEqual(errors, [])
        self.assertEqual(sample_results, [True])
        summary = sampler.end_cycle(1)
        self.assertEqual(summary["start_resident_bytes"], 20)
        self.assertEqual(summary["end_resident_bytes"], 30)
        self.assertEqual(summary["sample_count"], 2)
        sampler.stop()

    def test_cycle_end_sample_and_close_are_one_serialized_boundary(self) -> None:
        reader = BlockingMemoryReader(
            [(10, 10), (20, 20), (30, 30), (40, 40)], blocked_read=1
        )
        sampler = base.ProcessMemorySampler(0, 1024, 1.0, reader=reader)
        sampler.begin_cycle(1)
        errors: list[BaseException] = []
        summaries: list[dict] = []

        def sample() -> None:
            try:
                sampler.sample_now()
            except BaseException as error:  # pragma: no cover - collected across the test thread
                errors.append(error)

        def end() -> None:
            try:
                summaries.append(sampler.end_cycle(1))
            except BaseException as error:  # pragma: no cover - collected across the test thread
                errors.append(error)

        sample_thread = threading.Thread(target=sample)
        end_thread = threading.Thread(target=end)
        sample_thread.start()
        self.assertTrue(reader.entered.wait(timeout=1.0))
        end_thread.start()
        end_thread.join(timeout=0.05)
        self.assertTrue(end_thread.is_alive())
        reader.release.set()
        sample_thread.join(timeout=1.0)
        end_thread.join(timeout=1.0)

        self.assertEqual(errors, [])
        self.assertEqual(len(summaries), 1)
        self.assertEqual(summaries[0]["start_resident_bytes"], 10)
        self.assertEqual(summaries[0]["end_resident_bytes"], 30)
        self.assertEqual(summaries[0]["sample_count"], 3)
        self.assertTrue(sampler.sample_now())
        self.assertEqual(
            sampler.evidence(include_samples=False)["cycles"][0]["end_resident_bytes"],
            30,
        )
        sampler.stop()

    def test_stop_does_not_close_a_reader_under_an_inflight_sample(self) -> None:
        reader = BlockingMemoryReader([(10, 10), (20, 20)], blocked_read=1)
        sampler = base.ProcessMemorySampler(0, 1024, 0.01, reader=reader)
        sampler.start()
        self.assertTrue(reader.entered.wait(timeout=1.0))

        sampler.stop()
        self.assertFalse(reader.closed)
        self.assertFalse(sampler.evidence(include_samples=False)["sampling_complete"])
        self.assertIn("did not stop", sampler.failure_message("client") or "")

        reader.release.set()
        sampler.stop()
        self.assertTrue(reader.closed)
        self.assertTrue(sampler.evidence(include_samples=False)["sampling_complete"])

    def test_node_abort_reaps_process_before_bounded_blocked_sampler_cleanup(self) -> None:
        reader = BlockingMemoryReader([(10, 10), (20, 20)], blocked_read=1)
        sampler = base.ProcessMemorySampler(0, 1024, 0.01, reader=reader)
        sampler.start()
        self.assertTrue(reader.entered.wait(timeout=1.0))

        process = FakeProcess()
        node = base.NodeProcess.__new__(base.NodeProcess)
        node.process = process
        node.memory_sampler = sampler
        joined: list[float] = []
        node._join_readers = joined.append

        node.stop(0.25)

        self.assertTrue(process.terminated)
        self.assertEqual(process.wait_calls, [0.25])
        self.assertEqual(joined, [0.25])
        self.assertFalse(reader.closed)
        self.assertIn("did not stop", sampler.failure_message("host") or "")
        reader.release.set()
        sampler.stop()
        self.assertTrue(reader.closed)

    def make_plateau_scenario(
        self, host_ends: list[int], client_ends: list[int], maximum_range: int = 10
    ) -> long_lived.LongLivedScenario:
        scenario = long_lived.LongLivedScenario.__new__(long_lived.LongLivedScenario)
        scenario.requested_cycles = len(host_ends)
        scenario.args = SimpleNamespace(
            memory_warmup_cycles=2,
            max_post_warmup_range_bytes=maximum_range,
        )
        scenario.nodes = {
            "host": FakeMemoryNode(host_ends),
            "client": FakeMemoryNode(client_ends),
        }
        scenario.memory_plateau = {}
        return scenario

    def test_post_warmup_memory_plateau_records_a_bounded_range(self) -> None:
        scenario = self.make_plateau_scenario(
            [50, 75, 100, 104, 101],
            [60, 70, 200, 198, 203],
        )
        scenario._validate_memory_plateau()

        self.assertEqual(scenario.memory_plateau["host"]["observed_cycles"], 3)
        self.assertEqual(scenario.memory_plateau["host"]["end_resident_range_bytes"], 4)
        self.assertEqual(scenario.memory_plateau["host"]["net_end_resident_change_bytes"], 1)
        self.assertEqual(scenario.memory_plateau["client"]["end_resident_range_bytes"], 5)
        self.assertEqual(
            scenario.memory_plateau["client"]["maximum_allowed_range_bytes"], 10
        )

    def test_post_warmup_memory_plateau_rejects_excessive_range(self) -> None:
        scenario = self.make_plateau_scenario(
            [50, 75, 100, 111, 122],
            [60, 70, 200, 201, 202],
        )
        with self.assertRaisesRegex(base.ScenarioFailure, "post-warm-up.*exceeded"):
            scenario._validate_memory_plateau()

    def test_memory_plateau_rejects_duplicate_or_missing_cycle_intervals(self) -> None:
        scenario = self.make_plateau_scenario(
            [50, 75, 100, 101, 102],
            [60, 70, 200, 201, 202],
        )
        scenario.nodes["host"].cycles[2]["cycle"] = 2
        with self.assertRaisesRegex(base.ScenarioFailure, "missing, duplicated, or out of order"):
            scenario._validate_memory_plateau()


class CycleProtocolTests(unittest.TestCase):
    def make_scenario(self, cycle: int, lobby_id: str) -> long_lived.LongLivedScenario:
        scenario = long_lived.LongLivedScenario.__new__(long_lived.LongLivedScenario)
        scenario.host_user_id = "h" * 32
        scenario.client_user_id = "c" * 32
        joined = {
            "status": "joined",
            "target_user_id": scenario.client_user_id,
        }
        host_events = [
            operation(cycle, 1, lobby_id, "create"),
            notification(cycle, 2, lobby_id, "notify_lobby_update"),
            operation(cycle, 3, lobby_id, "update"),
            notification(cycle, 4, lobby_id, "notify_member_status", **joined),
            notification(
                cycle,
                5,
                lobby_id,
                "notify_lobby_update",
            ),
            notification(
                cycle,
                6,
                lobby_id,
                "notify_member_update",
                target_user_id=scenario.client_user_id,
            ),
            notification(
                cycle,
                7,
                lobby_id,
                "notify_lobby_update",
            ),
            notification(
                cycle,
                8,
                lobby_id,
                "notify_member_status",
                status="left",
                target_user_id=scenario.client_user_id,
            ),
            notification(cycle, 9, lobby_id, "notify_lobby_update"),
            operation(cycle, 10, lobby_id, "destroy"),
        ]
        client_events = [
            notification(cycle, 1, lobby_id, "notify_member_status", **joined),
            operation(cycle, 2, lobby_id, "join"),
            notification(cycle, 3, lobby_id, "notify_lobby_update"),
            operation(cycle, 4, lobby_id, "update"),
            notification(
                cycle,
                5,
                lobby_id,
                "notify_member_update",
                target_user_id=scenario.client_user_id,
            ),
            notification(cycle, 6, lobby_id, "notify_lobby_update"),
            operation(cycle, 7, lobby_id, "leave"),
        ]
        scenario.nodes = {
            "host": SimpleNamespace(events=host_events),
            "client": SimpleNamespace(events=client_events),
        }
        return scenario

    def test_contract_is_scoped_to_one_cycle_and_accepts_update_variant(self) -> None:
        lobby_id = "a" * 32
        scenario = self.make_scenario(2, lobby_id)
        # A complete prior-cycle contract must not affect cycle 2's exact count or sequence.
        prior = self.make_scenario(1, "b" * 32)
        scenario.nodes["host"].events[0:0] = prior.nodes["host"].events
        scenario.nodes["client"].events[0:0] = prior.nodes["client"].events
        self.assertEqual(
            scenario._validate_cycle_contract(2, lobby_id),
            {"host": 10, "client": 7},
        )

    def test_host_owner_update_notification_order_and_cardinality_are_exact(self) -> None:
        lobby_id = "a" * 32
        for mutation in ("missing", "duplicate", "after_completion"):
            with self.subTest(mutation=mutation):
                scenario = self.make_scenario(2, lobby_id)
                events = scenario.nodes["host"].events
                notification_index = next(
                    index
                    for index, event in enumerate(events)
                    if event.get("event") == "notify_lobby_update"
                )
                if mutation == "missing":
                    events.pop(notification_index)
                    failure = "count mismatch"
                elif mutation == "duplicate":
                    events.insert(
                        notification_index + 1, dict(events[notification_index])
                    )
                    failure = "count mismatch"
                else:
                    completion_index = next(
                        index
                        for index, event in enumerate(events)
                        if event.get("event") == "callback_lobby_operation"
                        and event.get("operation") == "update"
                    )
                    events[notification_index], events[completion_index] = (
                        events[completion_index],
                        events[notification_index],
                    )
                    events[notification_index]["sequence"] = 2
                    events[completion_index]["sequence"] = 3
                    failure = "order or payload mismatch"

                with self.assertRaisesRegex(base.ScenarioFailure, failure):
                    scenario._validate_cycle_contract(2, lobby_id)

    def test_wrong_cycle_or_lobby_id_is_rejected(self) -> None:
        lobby_id = "a" * 32
        scenario = self.make_scenario(3, lobby_id)
        scenario.nodes["host"].events[-1]["lobby_id"] = "f" * 32
        with self.assertRaisesRegex(base.ScenarioFailure, "wrong LobbyId"):
            scenario._validate_cycle_contract(3, lobby_id)

    def test_cycle_controls_and_predicates_are_namespaced(self) -> None:
        self.assertEqual(
            long_lived.LongLivedScenario.cycle_control(12, "leave.ok"),
            "cycle-0012.leave.ok",
        )
        predicate = long_lived.LongLivedScenario.cycle_event(12, "left")
        self.assertTrue(predicate({"cycle": 12, "event": "left"}))
        self.assertFalse(predicate({"cycle": 11, "event": "left"}))

    def test_node_command_starts_with_the_emulator_when_there_is_one(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            node = root / "lobby_node.exe"
            dll = root / "EOSSDK-Win64-Shipping.dll"
            node.touch()
            dll.touch()
            paths = ["--node", str(node), "--dll", str(dll)]
            for options, start in (
                ([], [str(node)]),
                (["--emulator=wine", "--emulator=-x"], ["wine", "-x", str(node)]),
            ):
                fresh = base.Scenario(base.parse_args(paths + options), 1, root)
                same = long_lived.LongLivedScenario(long_lived.parse_args(paths + options), root)
                for scenario in (fresh, same):
                    command = scenario._node_command("host", "a", "b")
                    self.assertEqual(command[: len(start) + 1], start + ["--dll"])

    def test_abort_is_best_effort_across_both_nodes(self) -> None:
        scenario = long_lived.LongLivedScenario.__new__(long_lived.LongLivedScenario)
        host = FakeStopNode(RuntimeError("host stop failed"))
        client = FakeStopNode()
        scenario.nodes = {"host": host, "client": client}
        scenario.args = SimpleNamespace(shutdown_timeout=3.0)
        controls: list[str] = []
        scenario.publish_control = controls.append

        errors = scenario.abort()

        self.assertEqual(controls, ["abort"])
        self.assertEqual(host.calls, [3.0])
        self.assertEqual(client.calls, [3.0])
        self.assertEqual(errors, ["host abort cleanup failed: host stop failed"])

    def test_final_contract_recheck_rejects_an_event_arriving_after_cycle_validation(self) -> None:
        lobby_id = "a" * 32
        scenario = self.make_scenario(1, lobby_id)
        scenario.requested_cycles = 1
        scenario.initial_pids = {"host": 101, "client": 202}
        scenario.cycle_records = [
            {
                "cycle": 1,
                "lobby_id": lobby_id,
                "callback_notification_counts": {"host": 10, "client": 7},
            }
        ]
        for role, pid in scenario.initial_pids.items():
            user_id = scenario.host_user_id if role == "host" else scenario.client_user_id
            scenario.nodes[role].process = SimpleNamespace(pid=pid)
            scenario.nodes[role].events.extend(
                [
                    {"event": "ready", "user_id": user_id},
                    {"event": "cycle_ready", "cycle": 1},
                    {"event": "cycle_complete", "cycle": 1},
                    {"event": "complete", "user_id": user_id},
                ]
            )

        scenario.messages = queue.Queue()
        scenario.closed_stdout_roles = set()
        # This event models a callback queued after the first final completion but before EOF.
        late_event = notification(
                1,
                11,
                lobby_id,
                "notify_member_status",
                status="left",
                target_user_id=scenario.client_user_id,
        )
        late_event["role"] = "host"
        scenario.messages.put(("host", "event", late_event))
        scenario.messages.put(("host", "stdout_closed", None))
        scenario._drain_terminal_messages()
        self.assertIn("host", scenario.closed_stdout_roles)
        with self.assertRaisesRegex(base.ScenarioFailure, "count mismatch"):
            scenario._validate_global_contract()


class ManifestProvenanceTests(unittest.TestCase):
    def test_long_lived_manifest_binds_inputs_and_both_controller_scripts(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            node = root / "lobby_node.exe"
            dll = root / "EOSSDK-Win64-Shipping.dll"
            node.write_bytes(b"long-lived-node")
            dll.write_bytes(b"long-lived-dll")
            work_root = root / "evidence"

            class FakeScenario:
                def __init__(self, args: object, directory: Path) -> None:
                    self.args = args
                    self.directory = directory
                    self.host_user_id = "1" * 32
                    self.client_user_id = "2" * 32
                    self.cycle_records = [{"cycle": 1}, {"cycle": 2}]
                    self.initial_pids = {"host": 101, "client": 202}
                    self.memory_plateau = {"host": {}, "client": {}}

                def execute(self) -> None:
                    return None

                def abort(self) -> list[str]:
                    return []

                def process_memory_evidence(self, include_samples: bool) -> dict[str, object]:
                    del include_samples
                    return {"scope": long_lived.LONG_LIVED_MEMORY_SCOPE, "roles": {}}

                def diagnostics(self) -> str:
                    return ""

            output = io.StringIO()
            with (
                mock.patch.object(long_lived, "LongLivedScenario", FakeScenario),
                mock.patch.object(
                    base,
                    "capture_scenario_artifacts",
                    return_value=("runs/run-001", {"host": {}, "client": {}}, []),
                ),
                redirect_stdout(output),
            ):
                result = long_lived.main(
                    [
                        "--node",
                        str(node),
                        "--dll",
                        str(dll),
                        "--cycles",
                        "2",
                        "--work-root",
                        str(work_root),
                        "--retain-artifacts",
                    ]
                )

            self.assertEqual(result, 0)
            latest = json.loads((work_root / "latest.json").read_text(encoding="utf-8"))
            manifest = json.loads(
                (work_root / latest["manifest"]).read_text(encoding="utf-8")
            )
            self.assertEqual(
                manifest["input_binaries"],
                {
                    "lobby_node": {
                        "name": node.name,
                        "bytes": len(b"long-lived-node"),
                        "sha256": hashlib.sha256(b"long-lived-node").hexdigest(),
                    },
                    "eos_dll": {
                        "name": dll.name,
                        "bytes": len(b"long-lived-dll"),
                        "sha256": hashlib.sha256(b"long-lived-dll").hexdigest(),
                    },
                },
            )
            controller_scripts = manifest["oracle_provenance"]["controller_scripts"]
            expected_scripts = {
                "long_lived": Path(long_lived.__file__),
                "fresh_process_base": Path(base.__file__),
            }
            for label, path in expected_scripts.items():
                content = path.read_bytes()
                self.assertEqual(
                    controller_scripts[label],
                    {
                        "name": path.name,
                        "bytes": len(content),
                        "sha256": hashlib.sha256(content).hexdigest(),
                    },
                )
            self.assertEqual(
                manifest["oracle_provenance"]["python"],
                {
                    "implementation": sys.implementation.name,
                    "version": ".".join(str(part) for part in sys.version_info[:3]),
                },
            )


if __name__ == "__main__":
    unittest.main()
