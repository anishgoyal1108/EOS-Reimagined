#!/usr/bin/env python3
"""Focused validation for the lobby e2e evidence allowlist and retention policy."""

from __future__ import annotations

from contextlib import redirect_stderr, redirect_stdout
import hashlib
import io
import json
import os
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest import mock

import test_two_node_lobby as controller


class FakeMemoryReader:
    backend = "fake_process_counters"
    metric = "resident_set_bytes"

    def __init__(self, readings: list[tuple[int, int]]) -> None:
        self.readings = list(readings)
        self.closed = False

    def read(self) -> tuple[int, int] | None:
        if not self.readings:
            return None
        return self.readings.pop(0)

    def close(self) -> None:
        self.closed = True


class ProcessMemoryEvidenceTests(unittest.TestCase):
    def test_platform_reader_samples_current_process(self) -> None:
        reader = controller._make_process_memory_reader(os.getpid())
        try:
            reading = reader.read()
        finally:
            reader.close()

        self.assertIsNotNone(reading)
        assert reading is not None
        current, peak = reading
        self.assertGreater(current, 0)
        self.assertGreaterEqual(peak, current)

    def test_proc_reader_takes_a_process_that_exits_between_open_and_read_as_gone(self) -> None:
        with mock.patch.object(controller.Path, "is_file", return_value=True):
            reader = controller._ProcStatusMemoryReader(1)
        for error in (FileNotFoundError(), ProcessLookupError()):
            with mock.patch.object(controller.Path, "read_text", side_effect=error):
                self.assertIsNone(reader.read())

    def test_sampler_retains_bounded_samples_and_enforces_os_peak_cap(self) -> None:
        reader = FakeMemoryReader([(10, 12), (20, 24), (30, 36)])
        with mock.patch.object(controller, "MAX_RETAINED_MEMORY_SAMPLES", 2):
            sampler = controller.ProcessMemorySampler(
                pid=123,
                cap_bytes=25,
                interval_seconds=1.0,
                reader=reader,
            )
            self.assertTrue(sampler.sample_now())
            self.assertTrue(sampler.sample_now())
            self.assertTrue(sampler.sample_now())
            sampler.stop()

        evidence = sampler.evidence(include_samples=True)
        self.assertEqual(evidence["backend"], "fake_process_counters")
        self.assertEqual(evidence["sample_count"], 3)
        self.assertEqual(evidence["retained_sample_count"], 2)
        self.assertEqual(evidence["dropped_sample_count"], 1)
        self.assertEqual(evidence["peak_resident_bytes"], 36)
        self.assertTrue(evidence["cap_exceeded"])
        self.assertEqual(
            [sample["resident_bytes"] for sample in evidence["samples"]], [10, 30]
        )
        self.assertIn("does not establish", evidence["scope"])
        self.assertIn("exceeded", sampler.failure_message("host") or "")
        self.assertTrue(evidence["sampling_complete"])
        self.assertTrue(reader.closed)

    def test_suite_summary_aggregates_fresh_processes_without_samples(self) -> None:
        records = [
            {
                "process_memory": {
                    "roles": {
                        "host": {
                            "sample_count": 4,
                            "peak_resident_bytes": 100,
                            "cap_bytes": 512,
                            "cap_exceeded": False,
                            "samples": [{"resident_bytes": 80}],
                        },
                        "client": {
                            "sample_count": 3,
                            "peak_resident_bytes": 90,
                            "cap_bytes": 512,
                            "cap_exceeded": False,
                        },
                    }
                }
            },
            {
                "process_memory": {
                    "roles": {
                        "host": {
                            "sample_count": 5,
                            "peak_resident_bytes": 120,
                            "cap_bytes": 512,
                            "cap_exceeded": False,
                        },
                        "client": {
                            "sample_count": 6,
                            "peak_resident_bytes": 110,
                            "cap_bytes": 512,
                            "cap_exceeded": False,
                        },
                    }
                }
            },
        ]

        summary = controller.summarize_process_memory_runs(records)

        self.assertEqual(summary["roles"]["host"]["process_count"], 2)
        self.assertEqual(summary["roles"]["host"]["sample_count"], 9)
        self.assertEqual(summary["roles"]["host"]["peak_resident_bytes"], 120)
        self.assertEqual(summary["roles"]["client"]["sample_count"], 9)
        self.assertNotIn("samples", summary["roles"]["host"])
        self.assertIn("same-process", summary["scope"])

    def test_main_retains_samples_and_emits_run_and_suite_summaries(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            node = root / "lobby_node.exe"
            dll = root / "EOSSDK-Win64-Shipping.dll"
            node.write_bytes(b"node")
            dll.write_bytes(b"dll")
            work_root = root / "evidence"

            class FakeScenario:
                def __init__(self, args: object, run_number: int, directory: Path) -> None:
                    self.args = args
                    self.run_number = run_number
                    self.directory = directory
                    self.run_id = "run-01-test"
                    self.lobby_id = "lobby-test"
                    self.host_user_id = "1" * 32
                    self.client_user_id = "2" * 32

                def execute(self) -> None:
                    self.args.expected_ids.update(
                        {"host": self.host_user_id, "client": self.client_user_id}
                    )

                def abort(self) -> None:
                    pass

                def diagnostics(self) -> str:
                    return ""

                def process_memory_evidence(self, include_samples: bool) -> dict[str, object]:
                    roles: dict[str, object] = {}
                    for role, peak in (("host", 101), ("client", 202)):
                        evidence: dict[str, object] = {
                            "scope": controller.MEMORY_EVIDENCE_SCOPE,
                            "backend": "fake",
                            "metric": "working_set_bytes",
                            "sample_count": 2,
                            "peak_resident_bytes": peak,
                            "cap_bytes": 512 * controller.MIB,
                            "cap_exceeded": False,
                        }
                        if include_samples:
                            evidence["samples"] = [
                                {"elapsed_ms": 0, "resident_bytes": peak - 1},
                                {"elapsed_ms": 50, "resident_bytes": peak},
                            ]
                        roles[role] = evidence
                    return {"scope": controller.MEMORY_EVIDENCE_SCOPE, "roles": roles}

            output = io.StringIO()
            with (
                mock.patch.object(controller, "Scenario", FakeScenario),
                mock.patch.object(
                    controller,
                    "capture_scenario_artifacts",
                    return_value=("runs/run-001", {"host": {}, "client": {}}, []),
                ),
                redirect_stdout(output),
            ):
                result = controller.main(
                    [
                        "--node",
                        str(node),
                        "--dll",
                        str(dll),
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
                len(manifest["runs"][0]["process_memory"]["roles"]["host"]["samples"]),
                2,
            )
            self.assertEqual(
                manifest["process_memory"]["summary"]["roles"]["client"][
                    "peak_resident_bytes"
                ],
                202,
            )
            self.assertEqual(
                manifest["input_binaries"],
                {
                    "lobby_node": {
                        "name": node.name,
                        "bytes": 4,
                        "sha256": hashlib.sha256(b"node").hexdigest(),
                    },
                    "eos_dll": {
                        "name": dll.name,
                        "bytes": 3,
                        "sha256": hashlib.sha256(b"dll").hexdigest(),
                    },
                },
            )
            controller_bytes = Path(controller.__file__).read_bytes()
            self.assertEqual(
                manifest["oracle_provenance"]["controller_scripts"]["fresh_process"],
                {
                    "name": Path(controller.__file__).name,
                    "bytes": len(controller_bytes),
                    "sha256": hashlib.sha256(controller_bytes).hexdigest(),
                },
            )
            self.assertEqual(
                manifest["oracle_provenance"]["python"],
                {
                    "implementation": sys.implementation.name,
                    "version": ".".join(str(part) for part in sys.version_info[:3]),
                },
            )

            events = [json.loads(line) for line in output.getvalue().splitlines()]
            run_passed = next(event for event in events if event["event"] == "run_passed")
            suite_passed = next(event for event in events if event["event"] == "suite_passed")
            self.assertEqual(
                run_passed["process_memory"]["roles"]["host"]["peak_resident_bytes"],
                101,
            )
            self.assertNotIn("samples", run_passed["process_memory"]["roles"]["host"])
            self.assertEqual(
                suite_passed["process_memory"]["roles"]["client"][
                    "peak_resident_bytes"
                ],
                202,
            )


class ScenarioTerminalOracleTests(unittest.TestCase):
    @staticmethod
    def _callback(role: str, sequence: int, operation: str) -> dict[str, object]:
        return {
            "role": role,
            "event": "callback_lobby_operation",
            "operation": operation,
            "result_code": 0,
            "sequence": sequence,
            "lobby_id": "lobby-test",
        }

    @staticmethod
    def _notification(
        role: str, sequence: int, event: str, **fields: object
    ) -> dict[str, object]:
        return {
            "role": role,
            "event": event,
            "sequence": sequence,
            "lobby_id": "lobby-test",
            **fields,
        }

    def _scenario(self) -> controller.Scenario:
        scenario = controller.Scenario(SimpleNamespace(), 1, Path("."))
        scenario.lobby_id = "lobby-test"
        scenario.host_user_id = "1" * 32
        scenario.client_user_id = "2" * 32
        client_id = scenario.client_user_id

        host_events = [
            {"role": "host", "event": "ready", "user_id": scenario.host_user_id},
            self._callback("host", 1, "create"),
            self._notification("host", 2, "notify_lobby_update"),
            self._callback("host", 3, "update"),
            self._notification(
                "host",
                4,
                "notify_member_status",
                status="joined",
                target_user_id=client_id,
            ),
            self._notification("host", 5, "notify_lobby_update"),
            self._notification(
                "host", 6, "notify_member_update", target_user_id=client_id
            ),
            self._notification("host", 7, "notify_lobby_update"),
            self._notification(
                "host",
                8,
                "notify_member_status",
                status="left",
                target_user_id=client_id,
            ),
            self._notification("host", 9, "notify_lobby_update"),
            self._callback("host", 10, "destroy"),
            {"role": "host", "event": "complete", "user_id": scenario.host_user_id},
        ]
        client_events = [
            {"role": "client", "event": "ready", "user_id": scenario.client_user_id},
            self._notification(
                "client",
                1,
                "notify_member_status",
                status="joined",
                target_user_id=client_id,
            ),
            self._callback("client", 2, "join"),
            self._notification("client", 3, "notify_lobby_update"),
            self._notification(
                "client", 4, "notify_member_update", target_user_id=client_id
            ),
            self._callback("client", 5, "update"),
            self._notification("client", 6, "notify_lobby_update"),
            self._callback("client", 7, "leave"),
            {
                "role": "client",
                "event": "complete",
                "user_id": scenario.client_user_id,
            },
        ]
        scenario.nodes = {
            "host": SimpleNamespace(
                events=host_events, capture_complete=True, poll=lambda: 0
            ),
            "client": SimpleNamespace(
                events=client_events, capture_complete=True, poll=lambda: 0
            ),
        }
        return scenario

    def test_terminal_oracle_accepts_complete_eof_capture(self) -> None:
        scenario = self._scenario()
        for role in ("host", "client"):
            scenario.messages.put((role, "stdout_closed", None))

        scenario._validate_terminal_output_contract()

        self.assertEqual(scenario.closed_stdout_roles, {"host", "client"})

    def test_host_owner_update_notification_order_and_cardinality_are_exact(self) -> None:
        for mutation in ("missing", "duplicate", "after_completion"):
            with self.subTest(mutation=mutation):
                scenario = self._scenario()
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

                with self.assertRaisesRegex(controller.ScenarioFailure, failure):
                    scenario._validate_lobby_event_contract()

    def test_terminal_oracle_rejects_late_duplicate_after_complete(self) -> None:
        scenario = self._scenario()
        # The pre-shutdown oracle sees a valid exact contract.
        scenario._validate_lobby_event_contract()
        late_duplicate = self._callback("host", 8, "destroy")
        scenario.messages.put(("host", "event", late_duplicate))
        for role in ("host", "client"):
            scenario.messages.put((role, "stdout_closed", None))

        with self.assertRaisesRegex(
            controller.ScenarioFailure, "status after terminal completion"
        ):
            scenario._validate_terminal_output_contract()

        self.assertIs(scenario.nodes["host"].events[-1], late_duplicate)


class ArtifactPersistenceTests(unittest.TestCase):
    def test_cleanup_failure_fails_suite_and_retains_manifest(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            parent = Path(temporary)
            node = parent / "lobby_node.exe"
            dll = parent / "EOSSDK-Win64-Shipping.dll"
            node.write_bytes(b"node")
            dll.write_bytes(b"dll")
            work_root = parent / "evidence"

            class FakeScenario:
                def __init__(self, args: object, run_number: int, directory: Path) -> None:
                    self.args = args
                    self.run_number = run_number
                    self.directory = directory
                    self.run_id = "cleanup-failure"
                    self.lobby_id = "lobby-cleanup-failure"
                    self.host_user_id = "1" * 32
                    self.client_user_id = "2" * 32

                def execute(self) -> None:
                    self.args.expected_ids.update(
                        {"host": self.host_user_id, "client": self.client_user_id}
                    )

                def abort(self) -> None:
                    pass

                def process_memory_evidence(self, include_samples: bool) -> dict[str, object]:
                    roles = {
                        role: {
                            "scope": controller.MEMORY_EVIDENCE_SCOPE,
                            "backend": "fake",
                            "metric": "working_set_bytes",
                            "sample_count": 1,
                            "peak_resident_bytes": peak,
                            "cap_bytes": 512 * controller.MIB,
                            "cap_exceeded": False,
                        }
                        for role, peak in (("host", 101), ("client", 202))
                    }
                    return {"scope": controller.MEMORY_EVIDENCE_SCOPE, "roles": roles}

            real_rmtree = controller.shutil.rmtree

            def fail_workspace_cleanup(path: object, *args: object, **kwargs: object) -> None:
                if Path(path).name == "workspace":
                    raise OSError("simulated cleanup denial")
                real_rmtree(path, *args, **kwargs)

            output = io.StringIO()
            errors = io.StringIO()
            with (
                mock.patch.object(controller, "Scenario", FakeScenario),
                mock.patch.object(
                    controller,
                    "capture_scenario_artifacts",
                    return_value=("runs/run-001", {"host": {}, "client": {}}, []),
                ),
                mock.patch.object(controller.shutil, "rmtree", side_effect=fail_workspace_cleanup),
                redirect_stdout(output),
                redirect_stderr(errors),
            ):
                result = controller.main(
                    [
                        "--node",
                        str(node),
                        "--dll",
                        str(dll),
                        "--work-root",
                        str(work_root),
                        "--retain-artifacts",
                    ]
                )

            self.assertEqual(result, 1)
            latest = json.loads((work_root / "latest.json").read_text(encoding="utf-8"))
            manifest_path = work_root / latest["manifest"]
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            self.assertEqual(manifest["status"], "failed")
            self.assertIn("could not remove transient e2e workspace", manifest["error"])
            self.assertTrue((manifest_path.parent / "workspace").is_dir())
            self.assertFalse((manifest_path.parent / controller.ACTIVE_SUITE_MARKER).exists())
            self.assertIn('"event": "suite_failed"', errors.getvalue())

    def test_retained_suite_root_is_published_with_active_marker(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            work_root = Path(temporary)
            root = controller.create_retained_suite_root(work_root)

            self.assertTrue(root.name.startswith(controller.SUITE_DIRECTORY_PREFIX))
            self.assertTrue((root / controller.ACTIVE_SUITE_MARKER).is_file())
            self.assertFalse(
                any(
                    path.name.startswith(controller.CREATING_SUITE_PREFIX)
                    for path in work_root.iterdir()
                )
            )

    def test_capture_is_complete_relative_and_allowlisted(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            suite_root = Path(temporary) / "suite"
            source_run = suite_root / "workspace" / "run-001"
            nodes = {}
            for role in ("host", "client"):
                role_root = source_run / role
                logs = role_root / "logs"
                logs.mkdir(parents=True)
                (role_root / "eos_reimagined.json").write_text(
                    json.dumps({"instance_label": f"e2e-{role}"}) + "\n",
                    encoding="utf-8",
                )
                (logs / "runtime.json").write_text(
                    json.dumps({"schema_version": 1, "instance_label": f"e2e-{role}"})
                    + "\n",
                    encoding="utf-8",
                )
                (logs / "trace.jsonl").write_text(
                    json.dumps({"event": "Platform_Create", "role": role}) + "\n",
                    encoding="utf-8",
                )
                (role_root / "not-evidence.secret").write_text("do not retain\n", encoding="utf-8")
                nodes[role] = SimpleNamespace(
                    stdout_lines=[json.dumps({"event": "complete", "role": role})],
                    stderr_lines=[],
                    capture_complete=True,
                )

            scenario = SimpleNamespace(run_number=1, directory=source_run, nodes=nodes)
            artifact_directory, roles, errors = controller.capture_scenario_artifacts(
                scenario, suite_root
            )

            self.assertEqual(errors, [])
            self.assertEqual(artifact_directory, "runs/run-001")
            for role in ("host", "client"):
                self.assertEqual(
                    set(roles[role]), {"config", "runtime", "trace", "stdout", "stderr"}
                )
                for metadata in roles[role].values():
                    self.assertFalse(Path(metadata["path"]).is_absolute())
                    self.assertEqual(len(metadata["sha256"]), 64)
                retained_role = suite_root / artifact_directory / role
                self.assertFalse((retained_role / "not-evidence.secret").exists())
                self.assertTrue((retained_role / "stdout.jsonl").is_file())
                self.assertTrue((retained_role / "stderr.log").is_file())

    def test_oldest_run_artifacts_are_pruned(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            suite_root = Path(temporary)
            records = []
            for run in range(1, 5):
                relative = f"runs/run-{run:03d}"
                (suite_root / relative).mkdir(parents=True)
                records.append(
                    {
                        "run": run,
                        "artifacts_retained": True,
                        "artifact_directory": relative,
                        "roles": {"host": {}, "client": {}},
                        "process_memory": {
                            "roles": {
                                "host": {
                                    "peak_resident_bytes": run,
                                    "samples": [{"resident_bytes": run}],
                                    "samples_retained": True,
                                }
                            }
                        },
                    }
                )

            removed = controller.prune_run_artifacts(suite_root, records, 2)

            self.assertEqual(removed, [1, 2])
            self.assertFalse((suite_root / "runs" / "run-001").exists())
            self.assertFalse((suite_root / "runs" / "run-002").exists())
            self.assertTrue((suite_root / "runs" / "run-003").is_dir())
            self.assertTrue((suite_root / "runs" / "run-004").is_dir())
            self.assertNotIn("roles", records[0])
            self.assertIsNone(records[0]["artifact_directory"])
            self.assertNotIn(
                "samples", records[0]["process_memory"]["roles"]["host"]
            )
            self.assertFalse(
                records[0]["process_memory"]["roles"]["host"]["samples_retained"]
            )

    def test_suite_pruning_keeps_current_newest_and_unfinalized(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            work_root = Path(temporary)
            oldest = work_root / "lobby-e2e-20260101-000000-00000001"
            newest = work_root / "lobby-e2e-20260102-000000-00000002"
            current = work_root / "lobby-e2e-20260103-000000-00000003"
            active = work_root / "lobby-e2e-20260104-000000-00000004"
            legacy = work_root / "lobby-e2e-20250101-000000-legacy"
            for directory in (oldest, newest, current):
                directory.mkdir()
                (directory / "manifest.json").write_text("{}\n", encoding="utf-8")
            active.mkdir()
            (active / "manifest.json").write_text("{}\n", encoding="utf-8")
            (active / controller.ACTIVE_SUITE_MARKER).write_text("{}\n", encoding="utf-8")
            legacy.mkdir()
            (legacy / "profiles").mkdir()

            removed = controller.prune_suite_artifacts(work_root, current, 2)

            self.assertEqual(removed, [oldest.name])
            self.assertFalse(oldest.exists())
            self.assertTrue(active.is_dir())
            self.assertTrue(legacy.is_dir())
            self.assertTrue(newest.is_dir())
            self.assertTrue(current.is_dir())


if __name__ == "__main__":
    unittest.main()
