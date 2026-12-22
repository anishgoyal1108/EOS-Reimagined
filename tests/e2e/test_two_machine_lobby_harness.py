#!/usr/bin/env python3
"""File-protocol tests for two_machine_lobby.py; no SDK process or network is used."""

from __future__ import annotations

import importlib.util
import json
from pathlib import Path
import tempfile
import unittest
from unittest import mock


MODULE_PATH = Path(__file__).with_name("two_machine_lobby.py")
SPEC = importlib.util.spec_from_file_location("two_machine_lobby", MODULE_PATH)
assert SPEC is not None and SPEC.loader is not None
harness = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(harness)


HOST_ID = "a" * 32
CLIENT_ID = "b" * 32
LOBBY_ID = "allocated-two-machine-lobby"
HOST_MACHINE_GUID = "11111111-1111-1111-1111-111111111111"
CLIENT_MACHINE_GUID = "22222222-2222-2222-2222-222222222222"


def _binary_provenance() -> dict[str, dict[str, object]]:
    return {
        "node": {
            "name": "lobby_node.exe",
            "bytes": 123456,
            "sha256": "1" * 64,
        },
        "dll": {
            "name": "EOSSDK-Win64-Shipping.dll",
            "bytes": 654321,
            "sha256": "2" * 64,
        },
    }


def _host_events(run_id: str) -> list[dict[str, object]]:
    return [
        {"event": "ready", "role": "host", "user_id": HOST_ID},
        {
            "event": "callback_lobby_operation",
            "role": "host",
            "sequence": 1,
            "operation": "create",
            "result_code": 0,
            "lobby_id": LOBBY_ID,
        },
        {"event": "created", "role": "host", "lobby_id": LOBBY_ID},
        {
            "event": "notify_lobby_update",
            "role": "host",
            "sequence": 2,
            "lobby_id": LOBBY_ID,
        },
        {
            "event": "callback_lobby_operation",
            "role": "host",
            "sequence": 3,
            "operation": "update",
            "result_code": 0,
            "lobby_id": LOBBY_ID,
        },
        {
            "event": "members",
            "role": "host",
            "phase": "host_created",
            "lobby_id": LOBBY_ID,
            "members": [HOST_ID],
        },
        {
            "event": "published",
            "role": "host",
            "lobby_id": LOBBY_ID,
            "attribute_key": "build_id",
            "attribute_value": run_id,
        },
        {
            "event": "notify_member_status",
            "role": "host",
            "sequence": 4,
            "lobby_id": LOBBY_ID,
            "target_user_id": CLIENT_ID,
            "status": "joined",
        },
        {
            "event": "notify_lobby_update",
            "role": "host",
            "sequence": 5,
            "lobby_id": LOBBY_ID,
        },
        {
            "event": "members",
            "role": "host",
            "phase": "joined",
            "lobby_id": LOBBY_ID,
            "members": [HOST_ID, CLIENT_ID],
        },
        {
            "event": "notify_member_update",
            "role": "host",
            "sequence": 6,
            "lobby_id": LOBBY_ID,
            "target_user_id": CLIENT_ID,
        },
        {
            "event": "notify_lobby_update",
            "role": "host",
            "sequence": 7,
            "lobby_id": LOBBY_ID,
        },
        {
            "event": "member_attributes",
            "role": "host",
            "lobby_id": LOBBY_ID,
            "target_user_id": CLIENT_ID,
            "public_present": True,
            "public_value": "1",
            "private_present": False,
            "private_value": "",
        },
        {
            "event": "notify_member_status",
            "role": "host",
            "sequence": 8,
            "lobby_id": LOBBY_ID,
            "target_user_id": CLIENT_ID,
            "status": "left",
        },
        {
            "event": "notify_lobby_update",
            "role": "host",
            "sequence": 9,
            "lobby_id": LOBBY_ID,
        },
        {
            "event": "members",
            "role": "host",
            "phase": "after_leave",
            "lobby_id": LOBBY_ID,
            "members": [HOST_ID],
        },
        {
            "event": "callback_lobby_operation",
            "role": "host",
            "sequence": 10,
            "operation": "destroy",
            "result_code": 0,
            "lobby_id": LOBBY_ID,
        },
        {"event": "destroyed", "role": "host", "lobby_id": LOBBY_ID},
        {"event": "complete", "role": "host", "user_id": HOST_ID},
    ]


def _client_events(
    run_id: str, update_order: str = "callback_first"
) -> list[dict[str, object]]:
    events = [
        {"event": "ready", "role": "client", "user_id": CLIENT_ID},
        {
            "event": "discovered",
            "role": "client",
            "lobby_id": LOBBY_ID,
            "owner_id": HOST_ID,
            "max_members": 4,
            "available_slots": 3,
            "bucket_id": "gbx_internal",
            "attribute_key": "build_id",
            "attribute_value": run_id,
            "members": [],
        },
        {
            "event": "notify_member_status",
            "role": "client",
            "sequence": 1,
            "lobby_id": LOBBY_ID,
            "target_user_id": CLIENT_ID,
            "status": "joined",
        },
        {
            "event": "callback_lobby_operation",
            "role": "client",
            "sequence": 2,
            "operation": "join",
            "result_code": 0,
            "lobby_id": LOBBY_ID,
        },
        {
            "event": "notify_lobby_update",
            "role": "client",
            "sequence": 3,
            "lobby_id": LOBBY_ID,
        },
        {
            "event": "members",
            "role": "client",
            "phase": "joined",
            "lobby_id": LOBBY_ID,
            "members": [HOST_ID, CLIENT_ID],
        },
        {
            "event": "callback_lobby_operation",
            "role": "client",
            "sequence": 4,
            "operation": "update",
            "result_code": 0,
            "lobby_id": LOBBY_ID,
        },
        {
            "event": "notify_member_update",
            "role": "client",
            "sequence": 5,
            "lobby_id": LOBBY_ID,
            "target_user_id": CLIENT_ID,
        },
        {
            "event": "notify_lobby_update",
            "role": "client",
            "sequence": 6,
            "lobby_id": LOBBY_ID,
        },
        {
            "event": "member_attributes",
            "role": "client",
            "lobby_id": LOBBY_ID,
            "target_user_id": CLIENT_ID,
            "public_present": True,
            "public_value": "1",
            "private_present": True,
            "private_value": "eosr-private-local-v1",
        },
        {
            "event": "callback_lobby_operation",
            "role": "client",
            "sequence": 7,
            "operation": "leave",
            "result_code": 0,
            "lobby_id": LOBBY_ID,
        },
        {"event": "left", "role": "client", "lobby_id": LOBBY_ID},
        {"event": "complete", "role": "client", "user_id": CLIENT_ID},
    ]
    if update_order == "member_first":
        callback_index = next(
            index
            for index, event in enumerate(events)
            if event.get("event") == "callback_lobby_operation"
            and event.get("operation") == "update"
        )
        member_index = next(
            index
            for index, event in enumerate(events)
            if event.get("event") == "notify_member_update"
        )
        events[callback_index], events[member_index] = events[member_index], events[callback_index]
        events[callback_index]["sequence"] = 4
        events[member_index]["sequence"] = 5
    elif update_order != "callback_first":
        raise ValueError(f"unknown update order: {update_order}")
    return events


def _write_jsonl(path: Path, records: list[dict[str, object]]) -> None:
    path.write_text(
        "".join(json.dumps(record, sort_keys=True) + "\n" for record in records),
        encoding="utf-8",
    )


class SimulatedSession:
    def __init__(self, root: Path, update_order: str = "callback_first") -> None:
        self.session = harness.prepare_session(
            root,
            session_id="simulated-session",
            peer_timeout=0.2,
            search_timeout=0.2,
            join_timeout=0.2,
            coordination_timeout=0.2,
        )
        self.plan = harness.load_plan(self.session)
        self.events = {
            "host": _host_events(self.plan["run_id"]),
            "client": _client_events(self.plan["run_id"], update_order),
        }

    def publish(
        self,
        same_machine_label: bool = False,
        same_machine_proof: bool = False,
    ) -> None:
        machines = {
            "host": "PC-A",
            "client": "PC-A" if same_machine_label else "PC-B",
        }
        machine_guids = {
            "host": HOST_MACHINE_GUID,
            "client": HOST_MACHINE_GUID if same_machine_proof else CLIENT_MACHINE_GUID,
        }
        for role in harness.ROLES:
            binaries = _binary_provenance()
            machine_proof = harness._derive_machine_proof(
                self.plan, machine_guids[role]
            )
            claim = {
                "schema_version": harness.SCHEMA_VERSION,
                "session_id": self.plan["session_id"],
                "role": role,
                "machine_id": machines[role],
                "machine_proof": machine_proof,
                "harness_sha256": self.plan["machine_proof"]["harness_sha256"],
                "binaries": binaries,
            }
            harness._exclusive_write_json(
                self.session / "claims" / f"{role}.json",
                claim,
            )
            stream = self.session / "streams" / f"{role}.stdout.jsonl"
            _write_jsonl(stream, self.events[role])
            self._write_evidence(role, stream, claim)
            harness._atomic_write_json(
                self.session / "state" / f"{role}.json",
                {
                    **claim,
                    "status": "complete",
                    "exit_code": 0,
                    "evidence_status": "complete",
                },
            )

    def _write_evidence(
        self, role: str, stream: Path, claim: dict[str, object]
    ) -> None:
        root = self.session / "evidence" / role
        root.mkdir()
        files = {
            "config": root / "eos_reimagined.json",
            "runtime": root / "runtime.json",
            "trace": root / "trace.jsonl",
            "stdout": root / "stdout.jsonl",
            "stderr": root / "stderr.log",
        }
        files["config"].write_text("{}\n", encoding="utf-8")
        files["runtime"].write_text("{}\n", encoding="utf-8")
        files["trace"].write_text('{"event":"simulated"}\n', encoding="utf-8")
        files["stdout"].write_bytes(stream.read_bytes())
        files["stderr"].write_text("", encoding="utf-8")
        harness._atomic_write_json(
            root / "manifest.json",
            {
                "schema_version": harness.SCHEMA_VERSION,
                "role": role,
                "status": "complete",
                "harness_sha256": claim["harness_sha256"],
                "machine_proof": claim["machine_proof"],
                "artifacts": {
                    name: harness._metadata(path, root) for name, path in files.items()
                },
                "binaries": claim["binaries"],
                "input_binaries_unchanged": True,
            },
        )


class TwoMachineLobbyFileProtocolTests(unittest.TestCase):
    def test_prepare_records_pending_execution_without_claiming_a_run(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            session = harness.prepare_session(Path(temporary), "pending-session")
            plan = harness.load_plan(session)
            self.assertEqual(plan["execution"]["status"], "pending")
            self.assertFalse((session / "result.json").exists())
            self.assertEqual(plan["discovery_ports"], [45940, 45949])
            self.assertEqual(
                plan["machine_proof"]["method"], harness.MACHINE_PROOF_METHOD
            )
            self.assertEqual(
                plan["machine_proof"]["harness_sha256"], harness._harness_sha256()
            )

    def test_jsonl_tailer_waits_for_a_complete_shared_record(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "host.stdout.jsonl"
            path.write_bytes(b'{"event":"ready","role":"host"')
            tail = harness.JsonLineTail(path, "host")
            self.assertEqual(tail.poll(), [])
            with path.open("ab") as stream:
                stream.write(b"}\n")
            self.assertEqual(tail.poll(), [{"event": "ready", "role": "host"}])

    def test_exclusive_claim_rejects_a_second_role_owner(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "host.json"
            harness._exclusive_write_json(path, {"role": "host"})
            with self.assertRaises(FileExistsError):
                harness._exclusive_write_json(path, {"role": "host"})

    def test_callback_first_update_variant_passes_full_oracle(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            simulated = SimulatedSession(Path(temporary))
            simulated.publish()
            result = harness.Coordinator(
                simulated.session, startup_timeout=0.2, poll_interval=0.001
            ).execute()
            self.assertEqual(result["status"], "passed")
            self.assertEqual(result["machines"], {"host": "PC-A", "client": "PC-B"})
            self.assertEqual(
                (simulated.session / "control" / "host.peer-id").read_text().strip(),
                CLIENT_ID,
            )
            self.assertTrue((simulated.session / "control" / "leave.ok").is_file())
            self.assertTrue((simulated.session / "control" / "destroy.ok").is_file())

    def test_member_update_first_variant_passes_full_oracle(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            simulated = SimulatedSession(Path(temporary), update_order="member_first")
            simulated.publish()
            result = harness.Coordinator(
                simulated.session, startup_timeout=0.2, poll_interval=0.001
            ).execute()
            self.assertEqual(result["status"], "passed")

    def test_host_owner_update_notification_order_and_cardinality_are_exact(self) -> None:
        for mutation in ("missing", "duplicate", "after_completion"):
            with (
                self.subTest(mutation=mutation),
                tempfile.TemporaryDirectory() as temporary,
            ):
                simulated = SimulatedSession(Path(temporary))
                events = simulated.events["host"]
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

                simulated.publish()
                with self.assertRaisesRegex(harness.HarnessFailure, failure):
                    harness.Coordinator(
                        simulated.session, startup_timeout=0.2, poll_interval=0.001
                    ).execute()

    def test_same_human_readable_machine_labels_are_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            simulated = SimulatedSession(Path(temporary))
            simulated.publish(same_machine_label=True)
            with self.assertRaisesRegex(
                harness.HarnessFailure, "distinct human-readable machine labels"
            ):
                harness.Coordinator(
                    simulated.session, startup_timeout=0.2, poll_interval=0.001
                ).execute()

    def test_distinct_labels_with_same_windows_installation_are_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            simulated = SimulatedSession(Path(temporary))
            simulated.publish(same_machine_proof=True)
            with self.assertRaisesRegex(
                harness.HarnessFailure, "same Windows installation proof"
            ):
                harness.Coordinator(
                    simulated.session, startup_timeout=0.2, poll_interval=0.001
                ).execute()

    def test_machine_proof_is_normalized_and_scoped_to_the_session(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            first = harness.load_plan(harness.prepare_session(root, "first-session"))
            second = harness.load_plan(harness.prepare_session(root, "second-session"))
            canonical = harness._derive_machine_proof(first, HOST_MACHINE_GUID)
            decorated = harness._derive_machine_proof(
                first, "{11111111111111111111111111111111}"
            )
            self.assertEqual(canonical, decorated)
            self.assertNotEqual(
                canonical,
                harness._derive_machine_proof(second, HOST_MACHINE_GUID),
            )

    def test_missing_machine_proof_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            simulated = SimulatedSession(Path(temporary))
            simulated.publish()
            path = simulated.session / "claims" / "host.json"
            claim = harness._read_json_object(path, "host claim")
            del claim["machine_proof"]
            harness._atomic_write_json(path, claim)
            with self.assertRaisesRegex(harness.HarnessFailure, "invalid machine proof"):
                harness.Coordinator(
                    simulated.session, startup_timeout=0.2, poll_interval=0.001
                ).execute()

    def test_claim_from_a_different_harness_build_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            simulated = SimulatedSession(Path(temporary))
            simulated.publish()
            path = simulated.session / "claims" / "client.json"
            claim = harness._read_json_object(path, "client claim")
            claim["harness_sha256"] = "f" * 64
            harness._atomic_write_json(path, claim)
            with self.assertRaisesRegex(harness.HarnessFailure, "different harness build"):
                harness.Coordinator(
                    simulated.session, startup_timeout=0.2, poll_interval=0.001
                ).execute()

    def test_local_machine_proof_fails_closed_when_machine_guid_is_unavailable(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            session = harness.prepare_session(Path(temporary), "no-guid-session")
            plan = harness.load_plan(session)
            with mock.patch.object(
                harness,
                "_read_windows_machine_guid",
                side_effect=harness.HarnessFailure("could not read Windows MachineGuid"),
            ):
                with self.assertRaisesRegex(
                    harness.HarnessFailure, "could not read Windows MachineGuid"
                ):
                    harness._local_machine_proof(plan)

    def test_non_exact_join_roster_is_rejected_before_leave(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            simulated = SimulatedSession(Path(temporary))
            for event in simulated.events["client"]:
                if event.get("event") == "members" and event.get("phase") == "joined":
                    event["members"] = [HOST_ID]
            simulated.publish()
            with self.assertRaisesRegex(harness.HarnessFailure, "exact-two roster"):
                harness.Coordinator(
                    simulated.session, startup_timeout=0.2, poll_interval=0.001
                ).execute()
            self.assertFalse((simulated.session / "control" / "leave.ok").exists())

    def test_callback_sequence_mismatch_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            simulated = SimulatedSession(Path(temporary))
            for event in simulated.events["host"]:
                if event.get("event") == "notify_member_update":
                    event["sequence"] = 40
            simulated.publish()
            with self.assertRaisesRegex(harness.HarnessFailure, "not contiguous"):
                harness.Coordinator(
                    simulated.session, startup_timeout=0.2, poll_interval=0.001
                ).execute()

    def test_join_callback_before_joined_notification_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            simulated = SimulatedSession(Path(temporary))
            joined_index = next(
                index
                for index, event in enumerate(simulated.events["client"])
                if event.get("event") == "notify_member_status"
                and event.get("status") == "joined"
            )
            callback_index = next(
                index
                for index, event in enumerate(simulated.events["client"])
                if event.get("event") == "callback_lobby_operation"
                and event.get("operation") == "join"
            )
            events = simulated.events["client"]
            events[joined_index], events[callback_index] = (
                events[callback_index],
                events[joined_index],
            )
            events[joined_index]["sequence"] = 1
            events[callback_index]["sequence"] = 2
            simulated.publish()
            with self.assertRaisesRegex(harness.HarnessFailure, "order or payload mismatch"):
                harness.Coordinator(
                    simulated.session, startup_timeout=0.2, poll_interval=0.001
                ).execute()

    def test_tampered_final_evidence_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            simulated = SimulatedSession(Path(temporary))
            simulated.publish()
            (simulated.session / "evidence" / "client" / "runtime.json").write_text(
                '{"tampered":true}\n', encoding="utf-8"
            )
            with self.assertRaisesRegex(harness.HarnessFailure, "integrity validation"):
                harness.Coordinator(
                    simulated.session, startup_timeout=0.2, poll_interval=0.001
                ).execute()

    def test_claimed_different_binary_builds_are_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            simulated = SimulatedSession(Path(temporary))
            simulated.publish()
            path = simulated.session / "claims" / "client.json"
            claim = harness._read_json_object(path, "client claim")
            claim["binaries"]["dll"]["sha256"] = "3" * 64
            harness._atomic_write_json(path, claim)
            with self.assertRaisesRegex(
                harness.HarnessFailure, "claimed different dll builds"
            ):
                harness.Coordinator(
                    simulated.session, startup_timeout=0.2, poll_interval=0.001
                ).execute()

    def test_post_run_binary_manifest_mismatch_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            simulated = SimulatedSession(Path(temporary))
            simulated.publish()
            path = simulated.session / "evidence" / "client" / "manifest.json"
            manifest = harness._read_json_object(path, "client evidence manifest")
            manifest["binaries"]["dll"]["sha256"] = "3" * 64
            harness._atomic_write_json(path, manifest)
            with self.assertRaisesRegex(
                harness.HarnessFailure, "binary binding does not match its claim"
            ):
                harness.Coordinator(
                    simulated.session, startup_timeout=0.2, poll_interval=0.001
                ).execute()

    def test_tampered_final_state_machine_proof_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            simulated = SimulatedSession(Path(temporary))
            simulated.publish()
            path = simulated.session / "state" / "client.json"
            state = harness._read_json_object(path, "client state")
            state["machine_proof"]["sha256"] = "4" * 64
            harness._atomic_write_json(path, state)
            with self.assertRaisesRegex(
                harness.HarnessFailure, "finish cleanly with complete evidence"
            ):
                harness.Coordinator(
                    simulated.session, startup_timeout=0.2, poll_interval=0.001
                ).execute()

    def test_old_session_schema_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            session = harness.prepare_session(Path(temporary), "old-schema-session")
            path = session / "session.json"
            plan = harness._read_json_object(path, "session plan")
            plan["schema_version"] = harness.SCHEMA_VERSION - 1
            harness._atomic_write_json(path, plan)
            with self.assertRaisesRegex(
                harness.HarnessFailure, "unsupported schema or protocol"
            ):
                harness.load_plan(session)


if __name__ == "__main__":
    unittest.main()
