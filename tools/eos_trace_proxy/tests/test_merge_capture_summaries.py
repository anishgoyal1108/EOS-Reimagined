#!/usr/bin/env python3

from __future__ import annotations

import hashlib
import json
import pathlib
import subprocess
import sys
import tempfile


def event(run_id, namespace, order, time_us, direction, function, request_order=None,
          result=None, safe=None, local_user=None):
    instance = "host"
    return {
        "time_us": time_us,
        "pid": 100,
        "thread": 1,
        "order": order,
        "run_id": run_id,
        "instance_id": instance,
        "identity_namespace": namespace,
        "pairing_ready": True,
        "event_id": f"{run_id}/{instance}:{order}",
        "correlation_id": (
            f"{run_id}/{instance}:{order}" if direction == "call" else
            f"{run_id}/{instance}:{request_order}"),
        "direction": direction,
        "function": function,
        "ApiVersion": 1,
        "local_user": local_user,
        "request_order": request_order,
        "result": result,
        "safe": safe or {},
    }


def write_trace(path, events):
    path.write_text("".join(json.dumps(item) + "\n" for item in events), encoding="utf-8")


def summarize(tool, template, trace, imports, exports, output, capture_id, workflow):
    subprocess.run([
        sys.executable, str(tool / "scripts" / "summarize_trace.py"),
        "--template", str(template), "--trace", str(trace),
        "--imports", str(imports), "--proxy-exports", str(exports),
        "--capture-id", capture_id, "--workflow-label", workflow,
        "--workflow-note", "manual fixture observation",
        "--launcher-verified-legitimate-install", "--manual-launch-authorized",
        "--game-build-id", "fixture-build", "--game-executable-sha256", "c" * 64,
        "--genuine-dll-sha256", "a" * 64, "--proxy-dll-sha256", "b" * 64,
        "--sdk-version", "fixture-sdk", "--exact-export-parity-verified",
        "--require-ready-metadata", "--compact",
        "--generated-utc", "2026-07-18T04:00:00+00:00", "--output", str(output),
    ], check=True)


def main() -> int:
    tool = pathlib.Path(__file__).resolve().parents[1]
    compatibility = tool.parents[1] / "docs" / "compatibility"
    template = compatibility / "ror2-eos-api-template.json"
    checked_union = compatibility / "ror2-eos-api.json"
    with tempfile.TemporaryDirectory() as directory:
        root = pathlib.Path(directory)
        imports = root / "imports.json"
        exports = root / "proxy-exports.json"
        imports.write_text(json.dumps({"imports": []}), encoding="utf-8")
        exports.write_text(json.dumps({
            "schema_version": 1,
            "source": "original_dll",
            "source_sha256": "a" * 64,
            "export_count": 1,
            "wrapped_count": 1,
            "detailed_wrapper_count": 1,
            "generic_call_wrapper_count": 0,
            "untraced_forwarder_count": 0,
            "exports": [{
                "name": "EOS_Lobby_CreateLobby",
                "ordinal": 1,
                "wrapped": True,
                "trace_mode": "detailed",
                "forwarder": None,
            }],
        }), encoding="utf-8")

        run_a = "fixture-run-a"
        run_b = "fixture-run-b"
        ns_a = "identity#" + "1" * 32
        ns_b = "identity#" + "2" * 32
        user_a = "puid#" + "3" * 32
        # Deliberately reuse the token text under another namespace. The merger must neither
        # intersect it nor treat it as a cross-capture identity.
        user_b = user_a
        lobby_a = "lobby#" + "5" * 32
        trace_a = root / "run-a.jsonl"
        trace_b = root / "run-b.jsonl"
        write_trace(trace_a, [
            event(run_a, ns_a, 1, 100, "call", "EOS_Lobby_CreateLobby",
                  safe={"max_members": 4, "permission": 1}, local_user=user_a),
            event(run_a, ns_a, 2, 110, "return", "EOS_Lobby_CreateLobby", 1,
                  safe={"async_dispatch": True}, local_user=user_a),
            event(run_a, ns_a, 3, 120, "callback", "EOS_Lobby_CreateLobby", 1, 0,
                  {"lobby_id": lobby_a}, user_a),
            event(run_a, ns_a, 4, 130, "call", "EOS_LobbyModification_SetPermissionLevel",
                  safe={"permission": 0}),
            event(run_a, ns_a, 5, 140, "return",
                  "EOS_LobbyModification_SetPermissionLevel", 4, 0, {"permission": 0}),
            event(run_a, ns_a, 6, 150, "call", "EOS_Platform_Release"),
            event(run_a, ns_a, 7, 160, "return", "EOS_Platform_Release", 6),
            event(run_a, ns_a, 8, 170, "call", "EOS_Shutdown"),
            event(run_a, ns_a, 9, 180, "return", "EOS_Shutdown", 8, 0),
        ])
        write_trace(trace_b, [
            event(run_b, ns_b, 1, 200, "call", "EOS_Lobby_CreateLobbySearch",
                  safe={"max_results": 50}),
            event(run_b, ns_b, 2, 210, "return", "EOS_Lobby_CreateLobbySearch", 1, 0,
                  {"max_results": 50}),
            event(run_b, ns_b, 3, 220, "call", "EOS_LobbySearch_SetParameter", safe={
                "attribute": {"ApiVersion": 1, "key": "build_id", "value_type": 3,
                              "value_redacted": True},
                "comparison_op": 0,
            }),
            event(run_b, ns_b, 4, 230, "return", "EOS_LobbySearch_SetParameter", 3, 0),
            event(run_b, ns_b, 5, 240, "call", "EOS_LobbySearch_Find", local_user=user_b),
            event(run_b, ns_b, 6, 250, "return", "EOS_LobbySearch_Find", 5,
                  safe={"async_dispatch": True}, local_user=user_b),
            event(run_b, ns_b, 7, 260, "callback", "EOS_LobbySearch_Find", 5, 0,
                  local_user=user_b),
            event(run_b, ns_b, 8, 270, "call", "EOS_LobbySearch_GetSearchResultCount"),
            event(run_b, ns_b, 9, 280, "return", "EOS_LobbySearch_GetSearchResultCount", 8,
                  safe={"count": 6}),
            event(run_b, ns_b, 10, 290, "call", "EOS_LobbySearch_CopySearchResultByIndex",
                  safe={"index": 0}),
            event(run_b, ns_b, 11, 300, "return", "EOS_LobbySearch_CopySearchResultByIndex",
                  10, 0, {"index": 0}),
            event(run_b, ns_b, 12, 310, "call", "EOS_Platform_Release"),
            event(run_b, ns_b, 13, 320, "return", "EOS_Platform_Release", 12),
            event(run_b, ns_b, 14, 330, "call", "EOS_Shutdown"),
            event(run_b, ns_b, 15, 340, "return", "EOS_Shutdown", 14, 0),
        ])

        summary_a = root / "capture-a.json"
        summary_b = root / "capture-b.json"
        summarize(tool, template, trace_a, imports, exports, summary_a,
                  "capture-a", "create-settings-details-leave-start-exit")
        summarize(tool, template, trace_b, imports, exports, summary_b,
                  "capture-b", "browser-search-no-visible-lobbies-exit")
        summary_a_again = root / "capture-a-again.json"
        summarize(tool, template, trace_a, imports, exports, summary_a_again,
                  "capture-a", "create-settings-details-leave-start-exit")
        assert summary_a_again.read_bytes() == summary_a.read_bytes()
        a = json.loads(summary_a.read_text(encoding="utf-8"))
        b = json.loads(summary_b.read_text(encoding="utf-8"))
        assert a["capture"]["event_sequence_embedded"] is False and a["event_sequence"] == []
        assert a["capture"]["cleanly_closed"] is True
        assert a["capture"]["input_artifacts"]["traces"][0]["sha256"] == hashlib.sha256(
            trace_a.read_bytes()).hexdigest().upper()
        assert any(fact["function"] == "EOS_LobbySearch_GetSearchResultCount" and
                   fact["field"] == "count" and fact["value"] == 6
                   for fact in b["observed_safe_facts"])

        merged_path = root / "merged.json"
        subprocess.run([
            sys.executable, str(tool / "scripts" / "merge_capture_summaries.py"),
            "--template", str(template),
            "--capture-summary", str(summary_a),
            "--capture-summary", str(summary_b),
            "--output", str(merged_path),
        ], check=True)
        merged = json.loads(merged_path.read_text(encoding="utf-8"))
        assert merged["schema_version"] == 2
        assert merged["capture"]["aggregation"] == "set_union_of_independent_captures"
        assert merged["capture"]["cross_capture_order_established"] is False
        assert merged["capture"]["cross_capture_identity_comparable"] is False
        assert merged["capture"]["event_count"] == 24
        assert merged["event_sequence"] == []
        assert merged["paired_trace_evidence"]["authoritative_pairing_ready"] is False
        assert all("managed_reference" not in entry for entry in merged["apis"].values())
        assert merged["apis"]["EOS_Lobby_CreateLobby"][
            "historical_managed_reference_provenance"][
                "current_official_build_applicability"] == "not_established"
        assert [item["instance_ids"] for item in merged["runtime_evidence"]["captures"]] == [
            ["host"], ["host"]]
        create = merged["apis"]["EOS_Lobby_CreateLobby"]
        search = merged["apis"]["EOS_LobbySearch_Find"]
        assert create["observed_in"] == ["capture-a"]
        assert search["observed_in"] == ["capture-b"]
        assert search["observations_by_capture"]["capture-b"]["direction_counts"] == {
            "call": 1, "callback": 1, "return": 1}
        assert merged["observed_search_parameters"] == [{
            "ApiVersion": 1,
            "comparison_op": 0,
            "function": "EOS_LobbySearch_SetParameter",
            "key": "build_id",
            "value_redacted": True,
            "value_type": 3,
            "observed_in": ["capture-b"],
        }]
        managed = merged["static_analysis"]["managed_metadata"]
        defaults = managed["create_defaults"]
        assert defaults["permission_level"] == 1
        assert defaults["permission_level_name"] == "JoinViaPresence"
        assert "lobby" not in managed
        permission_observations = merged["runtime_evidence"]["lobby_permission_observations"]
        assert permission_observations["create_lobby"][0]["permission_level"] == 1
        assert permission_observations["later_modification_calls"] == [{
            "capture_id": "capture-a",
            "function": "EOS_LobbyModification_SetPermissionLevel",
            "permission_level": 0,
            "permission_level_name": "PublicAdvertised",
            "first_order": 4,
            "last_order": 4,
            "observation_count": 1,
            "later_than_observed_create_in_same_capture": True,
            "ordering_scope": "capture_local_order_only",
        }]
        rendered = merged_path.read_text(encoding="utf-8")
        assert user_a not in rendered and user_b not in rendered and lobby_a not in rendered
        merged_again = root / "merged-again.json"
        subprocess.run([
            sys.executable, str(tool / "scripts" / "merge_capture_summaries.py"),
            "--template", str(template),
            "--capture-summary", str(summary_a),
            "--capture-summary", str(summary_b),
            "--output", str(merged_again),
        ], check=True)
        assert merged_again.read_bytes() == merged_path.read_bytes()

        duplicate_output = root / "duplicate.json"
        duplicate_output.write_text("preexisting\n", encoding="utf-8")
        rejected = subprocess.run([
            sys.executable, str(tool / "scripts" / "merge_capture_summaries.py"),
            "--template", str(template),
            "--capture-summary", str(summary_a),
            "--capture-summary", str(summary_a),
            "--output", str(duplicate_output),
        ], capture_output=True, text=True)
        assert rejected.returncode == 2 and "duplicate capture_id" in rejected.stderr
        assert duplicate_output.read_text(encoding="utf-8") == "preexisting\n"

        malformed = json.loads(summary_b.read_text(encoding="utf-8"))
        malformed["capture"]["input_artifacts"]["traces"][0]["sha256"] = "not-a-hash"
        malformed_path = root / "malformed.json"
        malformed_path.write_text(json.dumps(malformed), encoding="utf-8")
        rejected_hash = subprocess.run([
            sys.executable, str(tool / "scripts" / "merge_capture_summaries.py"),
            "--template", str(template), "--capture-summary", str(malformed_path),
            "--output", str(root / "malformed-output.json"),
        ], capture_output=True, text=True)
        assert rejected_hash.returncode == 2 and "not a SHA-256 digest" in rejected_hash.stderr

        checked_summaries = [
            template.parent / "evidence" / "ror2-m1-runtime-01.json",
            template.parent / "evidence" / "ror2-m1-runtime-02.json",
        ]
        if all(path.is_file() for path in checked_summaries):
            checked_output = root / "checked-regenerated.json"
            checked_command = [
                sys.executable, str(tool / "scripts" / "merge_capture_summaries.py"),
                "--template", str(template),
                "--capture-summary", str(checked_summaries[0]),
                "--capture-summary", str(checked_summaries[1]),
            ]
            census = template.parent / "ror2-eos-import-census.json"
            if census.is_file():
                checked_command.extend(["--import-census", str(census)])
            checked_command.extend(["--output", str(checked_output)])
            subprocess.run(checked_command, check=True)
            assert checked_output.read_bytes() == checked_union.read_bytes()
            checked = json.loads(checked_union.read_text(encoding="utf-8"))
            static = checked["static_analysis"]
            recorded_census = static["static_module_import_census"]
            assert static["source_install_kind"] == "official_steam"
            assert static["historical_disqualified_source"]["source_install_kind"] == (
                "historical_disqualified_repack")
            assert recorded_census["module_candidates"] == 161
            assert recorded_census["modules_touching_eos"] == 4
            assert recorded_census["exact_inventory_sha256"] == hashlib.sha256(
                census.read_bytes()).hexdigest().upper()
            assert recorded_census["emulator_release_sha256"] == (
                "595D9B877936D34517D3BB88AF26604EDA7A956E95E26653DB3937D37A792ABF")
            managed = static["managed_metadata"]
            assert managed["source_install_kind"] == "historical_disqualified_repack"
            assert managed["current_official_build_applicability"] == "not_established"
            checked_defaults = managed["create_defaults"]
            assert checked_defaults["permission_level"] == 1
            assert checked_defaults["permission_level_name"] == "JoinViaPresence"
            assert checked_defaults["permission_level_evidence"]["observed_call_count"] == 4
            assert "lobby" not in managed
            assert checked["trace_coverage"]["scope"] == (
                "all named exports in the exact original DLL name-and-ordinal inventory")
            assert checked["trace_coverage"]["detailed_wrapper_count"] == 106
            assert checked["trace_coverage"][
                "argument_opaque_generic_call_wrapper_count"] == 566
            assert "566 generic routes are argument-opaque" in checked[
                "trace_coverage"]["limitation"]
            assert all("managed_reference" not in entry for entry in checked["apis"].values())
            for entry in checked["apis"].values():
                if "historical_managed_reference" in entry:
                    assert entry["historical_managed_reference_provenance"][
                        "source_install_kind"] == "historical_disqualified_repack"
                    assert entry["historical_managed_reference_provenance"][
                        "current_official_build_applicability"] == "not_established"
            expected_template_hash = hashlib.sha256(template.read_bytes()).hexdigest().upper()
            for capture in checked["runtime_evidence"]["captures"]:
                assert capture["input_artifacts"]["template"] == {
                    "file": template.name,
                    "sha256": expected_template_hash,
                }
            observed_permissions = checked["runtime_evidence"]["lobby_permission_observations"]
            assert observed_permissions["later_modification_calls"][0]["capture_id"] == (
                "m1-runtime-01")
            assert observed_permissions["later_modification_calls"][0]["permission_level"] == 0

        emitted_template = root / "emitted-template.json"
        emitted_again = root / "emitted-template-again.json"
        for output in (emitted_template, emitted_again):
            subprocess.run([
                sys.executable, str(tool / "scripts" / "merge_capture_summaries.py"),
                "--template", str(checked_union), "--emit-immutable-template",
                "--output", str(output),
            ], check=True)
        assert emitted_template.read_bytes() == emitted_again.read_bytes()
        assert emitted_template.read_bytes() == template.read_bytes()
        immutable = json.loads(template.read_text(encoding="utf-8"))
        assert immutable["artifact_kind"] == "compatibility_template"
        assert "runtime_evidence" not in immutable
        assert immutable["static_analysis"]["managed_metadata"][
            "create_defaults"]["permission_level"] == 0
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
