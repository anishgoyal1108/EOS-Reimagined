#!/usr/bin/env python3

from __future__ import annotations

import json
import pathlib
import subprocess
import sys
import tempfile


def main() -> int:
    tool = pathlib.Path(__file__).resolve().parents[1]
    template = tool.parents[1] / "docs" / "compatibility" / "ror2-eos-api-template.json"
    with tempfile.TemporaryDirectory() as directory:
        root = pathlib.Path(directory)
        trace = root / "trace.jsonl"
        imports = root / "imports.json"
        proxy_exports = root / "proxy-exports.json"
        output = root / "result.json"
        events = [{
            "order": 3, "direction": "notification",
            "function": "EOS_Lobby_AddNotifyLobbyMemberStatusReceived",
            "ApiVersion": None, "request_order": 1, "result": None,
            "local_user": "must-not-survive", "safe": {"secret": "must-not-survive"},
        }, {
            "order": 1, "direction": "call", "function": "EOS_LobbySearch_SetParameter",
            "ApiVersion": 1, "request_order": None, "result": None,
            "safe": {"attribute": {"ApiVersion": 1, "key": "mode", "value_type": 3,
                                    "value_redacted": True, "value": "must-not-survive"},
                     "comparison_op": 0},
        }, {
            "order": 2, "direction": "return", "function": "EOS_LobbySearch_SetParameter",
            "ApiVersion": 1, "request_order": 1, "result": 0,
            "safe": {"attribute_value": "must-not-survive"},
        }]
        trace.write_text("".join(json.dumps(event) + "\n" for event in events), encoding="utf-8")
        imports.write_text(json.dumps({"imports": [{
            "dll": "EOSSDK-Win64-Shipping.dll", "name": "EOS_Lobby_CreateLobby",
            "ordinal": None, "delayed": True,
        }, {
            "dll": "EOSSDK-Win64-Shipping.dll", "name": "must-not-survive",
            "ordinal": None, "delayed": False,
        }, {
            "dll": "EOSSDK-Win64-Shipping.dll", "name": None,
            "ordinal": 2, "delayed": False,
        }]}), encoding="utf-8")
        proxy_exports.write_text(json.dumps({
            "schema_version": 1, "source": "original_dll",
            "source_sha256": "a" * 64, "forward_module": "EOSSDKOriginal",
            "export_count": 2, "wrapped_count": 2,
            "detailed_wrapper_count": 1, "generic_call_wrapper_count": 1,
            "untraced_forwarder_count": 0,
            "exports": [
                {"name": "EOS_Lobby_CreateLobby", "ordinal": 1, "wrapped": True,
                 "trace_mode": "detailed", "forwarder": None},
                {"name": "EOS_Lobby_DestroyLobby", "ordinal": 2, "wrapped": True,
                 "trace_mode": "generic_call", "forwarder": None},
            ],
        }), encoding="utf-8")
        subprocess.run([
            sys.executable, str(tool / "scripts" / "summarize_trace.py"),
            "--template", str(template), "--trace", str(trace),
            "--imports", str(imports), "--output", str(output),
            "--proxy-exports", str(proxy_exports),
            "--generated-utc", "2026-07-18T04:00:00+00:00",
        ], check=True)
        result = json.loads(output.read_text(encoding="utf-8"))
        assert result["capture"]["status"] == "observed"
        assert result["trace_coverage"]["instrumentation_complete_for_inventory"] is True
        assert result["trace_coverage"]["scope"] == (
            "all named exports in the exact original DLL name-and-ordinal inventory")
        assert result["trace_coverage"]["detailed_wrapper_count"] == 1
        assert result["trace_coverage"]["argument_opaque_generic_call_wrapper_count"] == 1
        assert "argument-opaque" in result["trace_coverage"]["limitation"]
        assert result["apis"]["EOS_Lobby_CreateLobby"]["imported"] is True
        assert result["apis"]["EOS_Lobby_DestroyLobby"]["imported"] is True
        assert result["capture"]["unattributed_ordinal_import_count"] == 0
        assert result["apis"]["EOS_Lobby_CreateLobby"]["observed"] is False
        search = result["apis"]["EOS_LobbySearch_SetParameter"]
        assert search["imported"] is False and search["observed"] is True and search["api_versions"] == [1]
        assert all("managed_reference" not in entry for entry in result["apis"].values())
        historical_entries = [entry for entry in result["apis"].values()
                              if "historical_managed_reference" in entry]
        assert historical_entries
        assert all(entry["historical_managed_reference_provenance"] == {
            "source_install_kind": "historical_disqualified_repack",
            "source_ror2_module_sha256":
                "588266C417D7C6DA7D6F0ACBFAEA0DB94213765E8BCA99E4DCAA47873CDAC3FE",
            "current_official_build_applicability": "not_established",
            "runtime_evidence": False,
        } for entry in historical_entries)
        assert result["observed_operators"] == [0]
        assert result["observed_attributes"][0]["value_redacted"] is True
        assert "value" not in result["observed_attributes"][0]
        sequence = result["event_sequence"]
        assert [event["order"] for event in sequence] == [1, 2, 3]
        assert sequence[2]["direction"] == "notification" and sequence[2]["request_order"] == 1
        assert all(set(event) == {
            "time_us", "instance_id", "event_id", "correlation_id", "order", "direction",
            "function", "request_order", "result", "local_user", "identifiers",
        }
                   for event in sequence)
        rendered = json.dumps(sequence)
        assert "must-not-survive" not in rendered and '"safe"' not in rendered
        assert "must-not-survive" not in output.read_text(encoding="utf-8")

        run_id = "capture-20260717"
        namespace = "identity#" + "b" * 32
        lobby = "lobby#" + "c" * 32
        host_user = "puid#" + "d" * 32
        client_user = "puid#" + "e" * 32

        def paired_event(instance, order, time_us, direction, function, request_order=None,
                         result_code=None, local_user=None, safe=None):
            return {
                "time_us": time_us,
                "pid": 100 if instance == "host" else 200,
                "thread": 1,
                "order": order,
                "run_id": run_id,
                "instance_id": instance,
                "identity_namespace": namespace,
                "pairing_ready": True,
                "event_id": f"{run_id}/{instance}:{order}",
                "correlation_id": (
                    f"{run_id}/{instance}:{order}" if direction == "call" else
                    f"{run_id}/{instance}:{request_order}" if request_order is not None else None),
                "direction": direction,
                "function": function,
                "ApiVersion": 1,
                "local_user": local_user,
                "request_order": request_order,
                "result": result_code,
                "safe": safe or {},
            }

        host_trace = root / "host.jsonl"
        client_trace = root / "client.jsonl"
        paired_output = root / "paired.json"
        host_events = [
            paired_event("host", 1, 100, "call", "EOS_Lobby_CreateLobby",
                         local_user=host_user, safe={"lobby_id": lobby}),
            paired_event("host", 2, 110, "return", "EOS_Lobby_CreateLobby", 1,
                         local_user=host_user, safe={"async_dispatch": True}),
            paired_event("host", 3, 130, "callback", "EOS_Lobby_CreateLobby", 1, 0,
                         host_user, {"lobby_id": lobby}),
        ]
        client_events = [
            paired_event("client", 1, 105, "call", "EOS_Lobby_JoinLobby",
                         local_user=client_user, safe={"lobby_id": lobby}),
            paired_event("client", 2, 115, "return", "EOS_Lobby_JoinLobby", 1,
                         local_user=client_user, safe={"async_dispatch": True}),
            paired_event("client", 3, 125, "callback", "EOS_Lobby_JoinLobby", 1, 0,
                         client_user, {"lobby_id": lobby, "target_user": host_user}),
        ]
        host_trace.write_text("".join(json.dumps(event) + "\n" for event in host_events),
                              encoding="utf-8")
        client_trace.write_text("".join(json.dumps(event) + "\n" for event in client_events),
                                encoding="utf-8")
        subprocess.run([
            sys.executable, str(tool / "scripts" / "summarize_trace.py"),
            "--template", str(template), "--trace", str(host_trace),
            "--trace", str(client_trace), "--output", str(paired_output),
        ], check=True)
        paired = json.loads(paired_output.read_text(encoding="utf-8"))
        evidence = paired["paired_trace_evidence"]
        assert evidence["status"] == "ready" and evidence["authoritative_pairing_ready"] is True
        assert evidence["run_id"] == run_id and evidence["identity_namespace"] == namespace
        assert evidence["instance_ids"] == ["client", "host"]
        assert evidence["deterministic_merge"] is True
        assert evidence["shared_puid_count"] == 1 and evidence["shared_lobby_count"] == 1
        assert evidence["async_callback_deferral"] == {
            "async_return_count": 2,
            "callback_count": 2,
            "callback_after_return_count": 2,
            "callback_before_return_count": 0,
            "callback_without_call_count": 0,
            "callback_without_return_count": 0,
            "async_return_without_call_count": 0,
            "return_without_callback_count": 0,
            "proven_for_all_observed_callbacks": True,
        }
        paired_sequence = paired["event_sequence"]
        assert [event["event_id"] for event in paired_sequence] == [
            f"{run_id}/host:1", f"{run_id}/client:1", f"{run_id}/host:2",
            f"{run_id}/client:2", f"{run_id}/client:3", f"{run_id}/host:3",
        ]
        assert paired_sequence[-1]["identifiers"]["lobby_id"] == lobby
        assert paired_sequence[-1]["local_user"] == host_user
        assert "pid" not in json.dumps(paired_sequence)

        mismatched_trace = root / "mismatched.jsonl"
        mismatched_output = root / "mismatched-result.json"
        mismatched = dict(client_events[0])
        mismatched["run_id"] = "wrong-run"
        mismatched["event_id"] = "wrong-run/client:1"
        mismatched["correlation_id"] = "wrong-run/client:1"
        mismatched_trace.write_text(json.dumps(mismatched) + "\n", encoding="utf-8")
        rejected_pair = subprocess.run([
            sys.executable, str(tool / "scripts" / "summarize_trace.py"),
            "--template", str(template), "--trace", str(host_trace),
            "--trace", str(mismatched_trace), "--output", str(mismatched_output),
        ], capture_output=True, text=True)
        assert rejected_pair.returncode == 2 and not mismatched_output.exists()

        raw_trace = root / "raw-identity.jsonl"
        raw_output = root / "raw-identity-result.json"
        raw_events = [dict(event) for event in client_events]
        raw_events[-1] = dict(raw_events[-1])
        raw_events[-1]["safe"] = {"lobby_id": lobby, "target_user": "raw-user-id"}
        raw_trace.write_text("".join(json.dumps(event) + "\n" for event in raw_events),
                             encoding="utf-8")
        rejected_raw = subprocess.run([
            sys.executable, str(tool / "scripts" / "summarize_trace.py"),
            "--template", str(template), "--trace", str(host_trace),
            "--trace", str(raw_trace), "--output", str(raw_output),
        ], capture_output=True, text=True)
        assert rejected_raw.returncode == 2 and not raw_output.exists()

        inline_trace = root / "inline-callback.jsonl"
        inline_output = root / "inline-callback-result.json"
        inline_events = [
            paired_event("client", 1, 105, "call", "EOS_Lobby_JoinLobby",
                         local_user=client_user, safe={"lobby_id": lobby}),
            paired_event("client", 2, 110, "callback", "EOS_Lobby_JoinLobby", 1, 0,
                         client_user, {"lobby_id": lobby, "target_user": host_user}),
            paired_event("client", 3, 115, "return", "EOS_Lobby_JoinLobby", 1,
                         local_user=client_user, safe={"async_dispatch": True}),
        ]
        inline_trace.write_text("".join(json.dumps(event) + "\n" for event in inline_events),
                                encoding="utf-8")
        subprocess.run([
            sys.executable, str(tool / "scripts" / "summarize_trace.py"),
            "--template", str(template), "--trace", str(host_trace),
            "--trace", str(inline_trace), "--output", str(inline_output),
        ], check=True)
        inline_evidence = json.loads(inline_output.read_text(encoding="utf-8"))["paired_trace_evidence"]
        assert inline_evidence["status"] == "incomplete"
        assert inline_evidence["authoritative_pairing_ready"] is False
        assert inline_evidence["async_callback_deferral"]["callback_before_return_count"] == 1
        assert inline_evidence["async_callback_deferral"]["proven_for_all_observed_callbacks"] is False

        empty_trace = root / "empty.jsonl"
        empty_output = root / "empty-result.json"
        empty_trace.write_text("", encoding="utf-8")
        subprocess.run([
            sys.executable, str(tool / "scripts" / "summarize_trace.py"),
            "--template", str(template), "--trace", str(empty_trace),
            "--output", str(empty_output),
        ], check=True)
        empty = json.loads(empty_output.read_text(encoding="utf-8"))
        assert empty["capture"]["status"] == "empty"
        assert empty["capture"]["event_count"] == 0 and empty["event_sequence"] == []
        assert empty["trace_coverage"]["instrumentation_complete_for_inventory"] is False
        assert not any(entry["observed"] for entry in empty["apis"].values())

        invalid_trace = root / "invalid.jsonl"
        invalid_output = root / "invalid-result.json"
        invalid_trace.write_text("{not-json}\n", encoding="utf-8")
        invalid_output.write_text("preexisting artifact\n", encoding="utf-8")
        invalid = subprocess.run([
            sys.executable, str(tool / "scripts" / "summarize_trace.py"),
            "--template", str(template), "--trace", str(invalid_trace),
            "--output", str(invalid_output),
        ], capture_output=True, text=True)
        assert invalid.returncode == 2
        assert invalid_output.read_text(encoding="utf-8") == "preexisting artifact\n"

        for index, invalid_safe in enumerate(([], False, 0, "")):
            semantic_trace = root / f"invalid-safe-{index}.jsonl"
            semantic_output = root / f"invalid-safe-{index}.json"
            semantic_event = dict(events[0])
            semantic_event["safe"] = invalid_safe
            semantic_trace.write_text(json.dumps(semantic_event) + "\n", encoding="utf-8")
            rejected = subprocess.run([
                sys.executable, str(tool / "scripts" / "summarize_trace.py"),
                "--template", str(template), "--trace", str(semantic_trace),
                "--output", str(semantic_output),
            ], capture_output=True, text=True)
            assert rejected.returncode == 2 and not semantic_output.exists()

        null_safe_trace = root / "null-safe.jsonl"
        null_safe_output = root / "null-safe.json"
        null_safe_event = dict(events[0])
        null_safe_event["safe"] = None
        null_safe_trace.write_text(json.dumps(null_safe_event) + "\n", encoding="utf-8")
        subprocess.run([
            sys.executable, str(tool / "scripts" / "summarize_trace.py"),
            "--template", str(template), "--trace", str(null_safe_trace),
            "--output", str(null_safe_output),
        ], check=True)

        strict_single_output = root / "strict-single.json"
        rejected_legacy_single = subprocess.run([
            sys.executable, str(tool / "scripts" / "summarize_trace.py"),
            "--template", str(template), "--trace", str(trace),
            "--capture-id", "strict-single", "--require-ready-metadata", "--compact",
            "--output", str(strict_single_output),
        ], capture_output=True, text=True)
        assert rejected_legacy_single.returncode == 2
        assert "lacks ready run/instance/identity metadata" in rejected_legacy_single.stderr
        assert not strict_single_output.exists()

        valid_inventory = json.loads(proxy_exports.read_text(encoding="utf-8"))
        inconsistent_inventories = []
        negative_counts = json.loads(json.dumps(valid_inventory))
        negative_counts["export_count"] = -1
        inconsistent_inventories.append(negative_counts)
        mismatched_counts = json.loads(json.dumps(valid_inventory))
        mismatched_counts["wrapped_count"] = 1
        inconsistent_inventories.append(mismatched_counts)
        mismatched_mode = json.loads(json.dumps(valid_inventory))
        mismatched_mode["exports"][0]["trace_mode"] = "forwarder_untraced"
        inconsistent_inventories.append(mismatched_mode)
        for index, inconsistent_inventory in enumerate(inconsistent_inventories):
            bad_inventory = root / f"bad-proxy-exports-{index}.json"
            bad_inventory_output = root / f"bad-proxy-exports-result-{index}.json"
            bad_inventory.write_text(json.dumps(inconsistent_inventory), encoding="utf-8")
            rejected = subprocess.run([
                sys.executable, str(tool / "scripts" / "summarize_trace.py"),
                "--template", str(template), "--trace", str(trace),
                "--proxy-exports", str(bad_inventory), "--output", str(bad_inventory_output),
            ], capture_output=True, text=True)
            assert rejected.returncode == 2 and not bad_inventory_output.exists()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
