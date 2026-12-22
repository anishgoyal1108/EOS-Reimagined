from __future__ import annotations

import importlib.util
import math
import pathlib
import sys
import tempfile
import unittest
from unittest import mock


TOOL_PATH = pathlib.Path(__file__).resolve().parents[1] / "tools" / "ror2_m6_resource_sample.py"
SPEC = importlib.util.spec_from_file_location("ror2_m6_resource_sample", TOOL_PATH)
assert SPEC is not None and SPEC.loader is not None
sampler = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = sampler
SPEC.loader.exec_module(sampler)


def identity(pid: int) -> dict[str, object]:
    return {
        "creation_time_100ns": 13_000_000_000_000_000 + pid,
        "image_path": r"c:\games\risk of rain 2.exe",
    }


def identities() -> dict[str, dict[str, object]]:
    return {"host": identity(1001), "client": identity(1002)}


def snapshot_reader(metric_reader):
    def read(pid: int) -> dict[str, object]:
        return {
            "process_identity": identity(pid),
            "metrics": metric_reader(pid),
        }
    return read


class M6ResourceSamplerTests(unittest.TestCase):
    def test_init_sample_and_exit_records_are_explicit_and_atomic_friendly(self) -> None:
        document = sampler.initialize_document(
            "m6-run", 1001, 1002, 10_000, 20_000, 20, identities())
        self.assertEqual(
            document["use_after_free_detector"]["status"], "unproven")

        def metrics(pid: int) -> dict[str, int]:
            return {
                "private_bytes": pid * 100,
                "working_set_bytes": pid * 80,
                "handle_count": pid % 100,
            }

        for cycle in range(11):
            phase = "baseline" if cycle == 0 else f"after-cycle-{cycle}"
            sampler.append_sample(document, cycle, phase, snapshot_reader(metrics))
        for role in ("host", "client"):
            self.assertEqual(
                [sample["cycle"] for sample in document["roles"][role]["samples"]],
                list(range(11)))
        with self.assertRaisesRegex(sampler.SampleError, "already has"):
            sampler.append_sample(
                document, 10, "after-cycle-10", snapshot_reader(metrics))

        with self.assertRaisesRegex(sampler.SampleError, "phase must be"):
            sampler.append_sample(document, 9, "cycle-nine", snapshot_reader(metrics))

        def exited(pids: dict[str, int], observed_identities: dict[str, object],
                   timeout: float) -> dict[str, int]:
            self.assertEqual(pids, {"host": 1001, "client": 1002})
            self.assertEqual(observed_identities, identities())
            self.assertEqual(timeout, 30)
            return {"host": 0, "client": 0}

        sampler.record_termination(document, 30, True, exited)
        self.assertEqual(document["deadlock_watchdog"]["status"], "passed")
        self.assertFalse(document["roles"]["host"]["termination"]["forced"])
        self.assertEqual(
            document["use_after_free_detector"]["status"], "unproven",
            "process survival/exit must never synthesize UAF coverage")

    def test_timeout_and_unattested_exit_do_not_claim_normal_termination(self) -> None:
        document = sampler.initialize_document(
            "m6-run", 1001, 1002, 1, 1, 1, identities())

        def timed_out(_pids: dict[str, int], _identities: dict[str, object],
                      _timeout: float) -> dict[str, int | None]:
            return {"host": 0, "client": None}

        sampler.record_termination(document, 5, False, timed_out)
        self.assertEqual(document["deadlock_watchdog"]["status"], "failed")
        self.assertIsNone(document["roles"]["host"]["termination"]["forced"])
        self.assertFalse(document["roles"]["client"]["termination"]["observed"])

        with self.assertRaisesRegex(sampler.SampleError, "must be finite"):
            sampler.record_termination(document, math.inf, False, timed_out)
        with self.assertRaisesRegex(sampler.SampleError, "must be finite"):
            sampler.record_termination(document, True, False, timed_out)

        complete = sampler.initialize_document(
            "m6-run", 1001, 1002, 1, 1, 1, identities())
        for cycle in range(11):
            sampler.append_sample(
                complete, cycle,
                "baseline" if cycle == 0 else f"after-cycle-{cycle}",
                snapshot_reader(lambda _pid: {
                    "private_bytes": 1,
                    "working_set_bytes": 1,
                    "handle_count": 1,
                }))
        sampler.record_termination(
            complete, 5, False,
            lambda _pids, _identities, _timeout: {"host": 0, "client": 0})
        self.assertEqual(complete["deadlock_watchdog"]["status"], "unproven")

    def test_malformed_metrics_are_rejected_before_either_role_is_mutated(self) -> None:
        document = sampler.initialize_document(
            "m6-run", 1001, 1002, 1, 1, 1, identities())

        def malformed(pid: int) -> dict[str, int | bool]:
            if pid == 1001:
                return {
                    "private_bytes": 10,
                    "working_set_bytes": 20,
                    "handle_count": 2,
                }
            return {
                "private_bytes": 10,
                "working_set_bytes": 20,
                "handle_count": False,
            }

        with self.assertRaisesRegex(sampler.SampleError, "non-negative integers"):
            sampler.append_sample(
                document, 0, "baseline", snapshot_reader(malformed))
        self.assertEqual(document["roles"]["host"]["samples"], [])
        self.assertEqual(document["roles"]["client"]["samples"], [])

        with self.assertRaisesRegex(sampler.SampleError, "contain exactly"):
            sampler.append_sample(
                document, 0, "baseline",
                snapshot_reader(
                    lambda _pid: {"private_bytes": 1, "working_set_bytes": 2}))
        self.assertEqual(document["roles"]["host"]["samples"], [])

    def test_termination_requires_boolean_attestation_and_exact_exit_roles(self) -> None:
        document = sampler.initialize_document(
            "m6-run", 1001, 1002, 1, 1, 1, identities())

        with self.assertRaisesRegex(sampler.SampleError, "boolean operator attestation"):
            sampler.record_termination(
                document, 5, 1,
                lambda _pids, _identities, _timeout: {"host": 0, "client": 0})

        for invalid_codes in (
                {"host": 0},
                {"host": 0, "client": 0, "spectator": 0},
                {"host": 0, "client": True}):
            with self.subTest(codes=invalid_codes):
                with self.assertRaisesRegex(sampler.SampleError, "invalid exit-code mapping"):
                    sampler.record_termination(
                        document, 5, False,
                        lambda _pids, _identities, _timeout,
                        result=invalid_codes: result)
        self.assertFalse(document["roles"]["host"]["termination"]["observed"])
        self.assertFalse(document["roles"]["client"]["termination"]["observed"])

    def test_wait_for_exit_rejects_invalid_pid_mapping_before_platform_access(self) -> None:
        with self.assertRaisesRegex(sampler.SampleError, "exactly the host and client"):
            sampler.wait_for_exit({"host": 1001}, identities(), 1)
        with self.assertRaisesRegex(sampler.SampleError, "must differ"):
            sampler.wait_for_exit(
                {"host": 1001, "client": 1001}, identities(), 1)
        with self.assertRaisesRegex(sampler.SampleError, "DWORD range"):
            sampler.wait_for_exit(
                {"host": 1001, "client": 1001 + (1 << 32)}, identities(), 1)

        with self.assertRaisesRegex(sampler.SampleError, "DWORD range"):
            sampler.initialize_document(
                "m6-run", 1001, 1001 + (1 << 32), 1, 1, 1, identities())

    def test_pid_reuse_identity_mismatch_fails_before_document_mutation(self) -> None:
        document = sampler.initialize_document(
            "m6-run", 1001, 1002, 1, 1, 1, identities())

        def reused(pid: int) -> dict[str, object]:
            observed = identity(pid)
            if pid == 1002:
                observed["creation_time_100ns"] = 99
            return {
                "process_identity": observed,
                "metrics": {
                    "private_bytes": 1,
                    "working_set_bytes": 1,
                    "handle_count": 1,
                },
            }

        with self.assertRaisesRegex(
                sampler.SampleError, "no longer identifies the initialized process"):
            sampler.append_sample(document, 0, "baseline", reused)
        self.assertEqual(document["roles"]["host"]["samples"], [])
        self.assertEqual(document["roles"]["client"]["samples"], [])

        document["roles"]["host"]["process_identity"] = {
            "creation_time_100ns": 1,
        }
        waiter_calls = 0

        def waiter(_pids, _identities, _timeout):
            nonlocal waiter_calls
            waiter_calls += 1
            return {"host": 0, "client": 0}

        with self.assertRaisesRegex(sampler.SampleError, "process identity"):
            sampler.record_termination(document, 1, False, waiter)
        self.assertEqual(waiter_calls, 0)

    def test_wait_for_exit_closes_handle_when_identity_read_fails(self) -> None:
        class FakeKernel:
            def __init__(self) -> None:
                self.closed: list[int] = []

            def OpenProcess(self, _access, _inherit, pid):
                return pid + 100

            def CloseHandle(self, handle):
                self.closed.append(handle)

        kernel = FakeKernel()
        with (mock.patch.object(sampler, "_require_windows"),
              mock.patch.object(sampler, "_kernel_api", return_value=(kernel, object())),
              mock.patch.object(
                  sampler, "_read_creation_time_from_handle",
                  side_effect=lambda _kernel, _handle, pid:
                  identity(pid)["creation_time_100ns"]),
              mock.patch.object(
                  sampler, "_read_exit_code_from_handle",
                  return_value=sampler.STILL_ACTIVE),
              mock.patch.object(
                  sampler, "_read_identity_from_handle",
                  side_effect=sampler.SampleError("identity read failed"))):
            with self.assertRaisesRegex(sampler.SampleError, "identity read failed"):
                sampler.wait_for_exit(
                    {"host": 1001, "client": 1002}, identities(), 1)
        self.assertEqual(kernel.closed, [1101])

    def test_wait_for_exit_accepts_matching_already_exited_process_handles(self) -> None:
        class FakeKernel:
            def __init__(self) -> None:
                self.closed: list[int] = []

            def OpenProcess(self, _access, _inherit, pid):
                return pid + 100

            def CloseHandle(self, handle):
                self.closed.append(handle)

        kernel = FakeKernel()
        with (mock.patch.object(sampler, "_require_windows"),
              mock.patch.object(sampler, "_kernel_api", return_value=(kernel, object())),
              mock.patch.object(
                  sampler, "_read_creation_time_from_handle",
                  side_effect=lambda _kernel, _handle, pid:
                  identity(pid)["creation_time_100ns"]),
              mock.patch.object(
                  sampler, "_read_exit_code_from_handle", return_value=0),
              mock.patch.object(
                  sampler, "_read_identity_from_handle",
                  side_effect=AssertionError(
                      "terminated processes must not require an image-path query"))):
            codes = sampler.wait_for_exit(
                {"host": 1001, "client": 1002}, identities(), 1)

        self.assertEqual(codes, {"host": 0, "client": 0})
        self.assertEqual(kernel.closed, [1101, 1102])

    def test_wait_for_exit_accepts_exit_racing_with_image_query(self) -> None:
        class FakeKernel:
            def __init__(self) -> None:
                self.closed: list[int] = []

            def OpenProcess(self, _access, _inherit, pid):
                return pid + 100

            def CloseHandle(self, handle):
                self.closed.append(handle)

        kernel = FakeKernel()
        exit_codes = {1001: iter((sampler.STILL_ACTIVE, 0)), 1002: iter((0,))}

        def exit_code(_kernel, _handle, pid):
            return next(exit_codes[pid])

        with (mock.patch.object(sampler, "_require_windows"),
              mock.patch.object(sampler, "_kernel_api", return_value=(kernel, object())),
              mock.patch.object(
                  sampler, "_read_creation_time_from_handle",
                  side_effect=lambda _kernel, _handle, pid:
                  identity(pid)["creation_time_100ns"]),
              mock.patch.object(
                  sampler, "_read_exit_code_from_handle",
                  side_effect=exit_code),
              mock.patch.object(
                  sampler, "_read_identity_from_handle",
                  side_effect=sampler.SampleError(
                      "QueryFullProcessImageNameW failed after exit"))):
            codes = sampler.wait_for_exit(
                {"host": 1001, "client": 1002}, identities(), 1)

        self.assertEqual(codes, {"host": 0, "client": 0})
        self.assertEqual(kernel.closed, [1101, 1102])

    def test_wait_for_exit_rejects_reused_exited_pid_by_creation_time(self) -> None:
        class FakeKernel:
            def __init__(self) -> None:
                self.closed: list[int] = []

            def OpenProcess(self, _access, _inherit, pid):
                return pid + 100

            def CloseHandle(self, handle):
                self.closed.append(handle)

        kernel = FakeKernel()

        def creation(_kernel, _handle, pid):
            if pid == 1002:
                return 99
            return identity(pid)["creation_time_100ns"]

        with (mock.patch.object(sampler, "_require_windows"),
              mock.patch.object(sampler, "_kernel_api", return_value=(kernel, object())),
              mock.patch.object(
                  sampler, "_read_creation_time_from_handle",
                  side_effect=creation),
              mock.patch.object(
                  sampler, "_read_exit_code_from_handle", return_value=0),
              mock.patch.object(
                  sampler, "_read_identity_from_handle",
                  side_effect=AssertionError(
                      "terminated processes must not require an image-path query"))):
            with self.assertRaisesRegex(
                    sampler.SampleError,
                    "client PID 1002 no longer identifies the initialized process"):
                sampler.wait_for_exit(
                    {"host": 1001, "client": 1002}, identities(), 1)

        self.assertEqual(kernel.closed, [1101, 1102])

    def test_corrupt_existing_samples_are_rejected_before_sampling_or_waiting(self) -> None:
        document = sampler.initialize_document(
            "m6-run", 1001, 1002, 1, 1, 1, identities())
        document["roles"]["host"]["samples"] = [1]
        metric_calls = 0

        def metrics(_pid: int) -> dict[str, int]:
            nonlocal metric_calls
            metric_calls += 1
            return {
                "private_bytes": 1,
                "working_set_bytes": 1,
                "handle_count": 1,
            }

        with self.assertRaisesRegex(sampler.SampleError, "must be an object"):
            sampler.append_sample(
                document, 0, "baseline", snapshot_reader(metrics))
        self.assertEqual(metric_calls, 0)

        waiter_calls = 0

        def waiter(_pids: dict[str, int], _identities: dict[str, object],
                   _timeout: float) -> dict[str, int]:
            nonlocal waiter_calls
            waiter_calls += 1
            return {"host": 0, "client": 0}

        with self.assertRaisesRegex(sampler.SampleError, "must be an object"):
            sampler.record_termination(document, 5, False, waiter)
        self.assertEqual(waiter_calls, 0)

    def test_atomic_writer_replaces_complete_json_document(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = pathlib.Path(directory) / "outside-controller" / "resources.json"
            document = sampler.initialize_document(
                "m6-run", 1001, 1002, 1, 1, 1, identities())
            sampler._atomic_write(path, document)
            loaded = sampler._read_document(path)
            self.assertEqual(loaded["run_id"], "m6-run")
            self.assertFalse(list(path.parent.glob("*.tmp")))

    def test_pathological_json_is_reported_as_sample_error(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = pathlib.Path(directory) / "resources.json"
            path.write_bytes(b'{"value":' + b"9" * 5000 + b'}')
            with self.assertRaisesRegex(sampler.SampleError, "could not read"):
                sampler._read_document(path)

            path.write_bytes(b"[" * 256 + b"0" + b"]" * 256)
            with self.assertRaisesRegex(sampler.SampleError, "nesting levels"):
                sampler._read_document(path)


if __name__ == "__main__":
    unittest.main()
