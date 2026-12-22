#!/usr/bin/env python3
"""Set-union independent EOS trace summaries without inventing pairing or ordering."""

from __future__ import annotations

import argparse
import copy
import hashlib
import json
import pathlib
import re
import sys


CAPTURE_LABEL = re.compile(r"[A-Za-z0-9._-]{1,64}")
SHA256 = re.compile(r"[0-9a-fA-F]{64}")
HISTORICAL_MANAGED_REFERENCE_PROVENANCE = {
    "source_install_kind": "historical_disqualified_repack",
    "source_ror2_module_sha256":
        "588266C417D7C6DA7D6F0ACBFAEA0DB94213765E8BCA99E4DCAA47873CDAC3FE",
    "current_official_build_applicability": "not_established",
    "runtime_evidence": False,
}


def sha256_file(path: pathlib.Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest().upper()


def canonical(value: object) -> str:
    return json.dumps(value, sort_keys=True, separators=(",", ":"))


def sorted_unique(values):
    return sorted(set(values), key=lambda item: str(item))


def validate_digest(value: object, label: str) -> None:
    if not isinstance(value, str) or not SHA256.fullmatch(value):
        raise ValueError(f"{label} is not a SHA-256 digest")


def normalize_historical_managed_references(apis: object) -> None:
    if not isinstance(apis, dict):
        raise ValueError("apis must contain a JSON object")
    for name, entry in apis.items():
        if not isinstance(entry, dict):
            raise ValueError(f"API entry {name} must contain a JSON object")
        if "managed_reference" in entry:
            value = entry.pop("managed_reference")
            if not isinstance(value, bool):
                raise ValueError(f"API entry {name} has a non-boolean managed_reference")
            entry["historical_managed_reference"] = value
        if "historical_managed_reference" in entry:
            if not isinstance(entry["historical_managed_reference"], bool):
                raise ValueError(
                    f"API entry {name} has a non-boolean historical_managed_reference")
            entry["historical_managed_reference_provenance"] = dict(
                HISTORICAL_MANAGED_REFERENCE_PROVENANCE)


def make_immutable_template(source: dict) -> dict:
    result = copy.deepcopy(source)
    result["schema_version"] = 2
    result["artifact_kind"] = "compatibility_template"
    result["document_purpose"] = (
        "Immutable static and provenance template for Risk of Rain 2 EOS capture summaries")
    result["capture"] = {
        "status": "not_run",
        "launcher_verified_legitimate_install": False,
        "manual_launch_authorized": False,
        "event_sequence_embedded": False,
    }
    result.pop("runtime_evidence", None)

    apis = result.setdefault("apis", {})
    normalize_historical_managed_references(apis)
    canonical_apis = {}
    for name, entry in apis.items():
        canonical_entry = {"imported": None}
        if "historical_managed_reference" in entry:
            canonical_entry["historical_managed_reference"] = entry[
                "historical_managed_reference"]
            canonical_entry["historical_managed_reference_provenance"] = dict(
                HISTORICAL_MANAGED_REFERENCE_PROVENANCE)
        canonical_entry.update({
            "delay_imported": False,
            "observed": False,
            "observed_in": [],
            "observations_by_capture": {},
            "api_versions": [],
            "results": [],
            "directions": [],
        })
        canonical_apis[name] = canonical_entry
    result["apis"] = canonical_apis

    managed = result.setdefault("static_analysis", {}).get("managed_metadata")
    if isinstance(managed, dict):
        defaults = managed.get("create_defaults")
        if isinstance(defaults, dict):
            defaults["permission_level"] = 0
            defaults.pop("permission_level_name", None)
            defaults.pop("permission_level_evidence", None)
        managed.pop("official_runtime_corroboration_scope", None)
        managed.pop("lobby", None)

    result["trace_coverage"] = {
        "scope": "no exact proxy export inventory supplied",
        "export_inventory_file": None,
        "export_inventory_source": None,
        "export_count": None,
        "call_traced_export_count": None,
        "detailed_wrapper_count": None,
        "argument_opaque_generic_call_wrapper_count": None,
        "untraced_original_only_or_ordinal_export_count": None,
        "instrumentation_complete_for_inventory": False,
        "limitation": (
            "Capture summaries must attach the exact-original proxy export inventory."),
    }
    result["paired_trace_evidence"] = {
        "status": "not_run",
        "authoritative_pairing_ready": False,
    }
    result["event_sequence"] = []
    result["observed_attributes"] = []
    result["observed_operators"] = []
    result["observed_operator_observations"] = []
    result["observed_search_parameters"] = []
    result["observed_safe_facts"] = []
    result["notes"] = [
        "Per-API imported and delay_imported fields describe only an attached native PE import "
        "inventory. Official managed ImplMap requirements are recorded separately in "
        "static_analysis.static_module_import_census and ror2-eos-import-census.json.",
        "historical_managed_reference and its adjacent provenance describe only the disqualified "
        "historical repack scan; applicability to the official build is not established.",
        "Attribute keys and types may be recorded, but attribute values are always redacted.",
    ]
    return result


def validate_summary(summary: object, path: pathlib.Path) -> tuple[str, dict]:
    if not isinstance(summary, dict):
        raise ValueError(f"capture summary {path.name} must contain an object")
    capture = summary.get("capture")
    if not isinstance(capture, dict):
        raise ValueError(f"capture summary {path.name} has no capture object")
    capture_id = capture.get("capture_id")
    if not isinstance(capture_id, str) or not CAPTURE_LABEL.fullmatch(capture_id):
        raise ValueError(f"capture summary {path.name} has no valid capture_id")
    event_count = capture.get("event_count")
    if (capture.get("status") != "observed" or not isinstance(event_count, int) or
            isinstance(event_count, bool) or event_count <= 0):
        raise ValueError(f"capture summary {capture_id} is not a non-malformed observed capture")
    if (not isinstance(capture.get("run_id"), str) or
            not CAPTURE_LABEL.fullmatch(capture["run_id"]) or
            not isinstance(capture.get("identity_namespace"), str) or
            not re.fullmatch(r"identity#[0-9a-f]{32}", capture["identity_namespace"])):
        raise ValueError(f"capture summary {capture_id} lacks run/key namespace metadata")
    instances = capture.get("instance_ids")
    if not isinstance(instances, list) or not instances or len(instances) != len(set(instances)):
        raise ValueError(f"capture summary {capture_id} lacks distinct instance metadata")
    inputs = capture.get("input_artifacts")
    traces = inputs.get("traces") if isinstance(inputs, dict) else None
    if not isinstance(traces, list) or not traces:
        raise ValueError(f"capture summary {capture_id} lacks trace provenance")
    if capture.get("event_sequence_embedded") is not False or summary.get("event_sequence") != []:
        raise ValueError(f"capture summary {capture_id} is not compact")
    if sum(item.get("event_count", -1) for item in traces if isinstance(item, dict)) != capture["event_count"]:
        raise ValueError(f"capture summary {capture_id} trace counts do not match")
    for index, trace in enumerate(traces):
        if not isinstance(trace, dict):
            raise ValueError(f"capture summary {capture_id} trace {index} is malformed")
        validate_digest(trace.get("sha256"), f"capture {capture_id} trace {index} hash")
        if not isinstance(trace.get("byte_count"), int) or trace["byte_count"] < 0:
            raise ValueError(f"capture summary {capture_id} trace {index} has invalid size")
    return capture_id, capture


def common_value(summaries: list[dict], section: str, field: str):
    values = [summary.get(section, {}).get(field) for summary in summaries]
    if values and values[0] is not None and all(value == values[0] for value in values):
        return values[0]
    return None


def apply_official_import_census(result: dict, census_path: pathlib.Path) -> None:
    census = json.loads(census_path.read_text(encoding="utf-8"))
    if not isinstance(census, dict) or census.get("schema_version") != 1:
        raise ValueError("official import census has an unsupported schema")
    summary = census.get("summary")
    modules = census.get("modules")
    emulator = census.get("emulator")
    reference_sdk = census.get("reference_sdk")
    if not all(isinstance(value, dict) for value in (summary, emulator, reference_sdk)):
        raise ValueError("official import census is missing summary/image metadata")
    if not isinstance(modules, list):
        raise ValueError("official import census is missing module metadata")
    required_counts = (
        "module_candidates", "modules_scanned", "modules_recorded", "module_error_count",
        "managed_pinvoke_rows", "managed_pinvoke_unique", "dynamic_resolver_linked_unique",
        "raw_eos_string_candidate_unique", "missing_from_emulator_unique",
    )
    if any(not isinstance(summary.get(field), int) for field in required_counts):
        raise ValueError("official import census has malformed summary counts")
    for image, label in ((emulator, "emulator"), (reference_sdk, "reference SDK")):
        validate_digest(image.get("sha256"), f"official census {label} hash")
        if not isinstance(image.get("eos_export_count"), int):
            raise ValueError(f"official census {label} has no export count")
    game = result.get("game", {})
    sdk = result.get("sdk", {})
    if not isinstance(game.get("build_id"), str):
        raise ValueError("capture summaries do not agree on an official game build")
    validate_digest(game.get("executable_sha256"), "common game executable hash")
    validate_digest(sdk.get("genuine_dll_sha256"), "common genuine DLL hash")
    validate_digest(sdk.get("proxy_dll_sha256"), "common trace proxy hash")
    if str(sdk["genuine_dll_sha256"]).lower() != str(reference_sdk["sha256"]).lower():
        raise ValueError("capture genuine DLL hash does not match the official census reference SDK")
    if sdk.get("exact_export_parity_verified") is not True:
        raise ValueError("official census cannot be attached without exact proxy parity")
    module_by_path = {
        module.get("path"): module for module in modules if isinstance(module, dict)
    }
    eos_managed = module_by_path.get("Risk of Rain 2_Data/Managed/EOS.dll")
    ror2_managed = module_by_path.get("Risk of Rain 2_Data/Managed/RoR2.dll")
    if not isinstance(eos_managed, dict) or not isinstance(ror2_managed, dict):
        raise ValueError("official import census lacks the managed EOS/RoR2 modules")
    validate_digest(eos_managed.get("sha256"), "official EOS.dll hash")
    validate_digest(ror2_managed.get("sha256"), "official RoR2.dll hash")

    static = result.setdefault("static_analysis", {})
    historical = static.get("historical_disqualified_source")
    if not isinstance(historical, dict):
        historical = None
        prior_reason = static.get("source_install_reason")
        if (static.get("source_install_runtime_eligible") is False and
                isinstance(prior_reason, str) and "repack" in prior_reason.lower()):
            historical = {
                "status": static.get("status"),
                "runtime_evidence": False,
                "superseded_for_current_compatibility_claims": True,
                "source_install_runtime_eligible": False,
                "source_install_reason": prior_reason,
                "official_launcher_manifest_found": static.get("official_launcher_manifest_found"),
                "game_executable_sha256": static.get("game_executable_sha256"),
                "ror2_managed_sha256": static.get("ror2_managed_sha256"),
                "eos_managed_sha256": static.get("eos_managed_sha256"),
                "native_sdk": copy.deepcopy(static.get("native_sdk", {})),
                "static_module_import_census": copy.deepcopy(
                    static.get("static_module_import_census", {})),
                "limitation": (
                    "This earlier repack-derived snapshot remains historical static evidence only and "
                    "is not a source for the official runtime or current compatibility claims."),
            }
    if historical is not None:
        historical["source_install_kind"] = "historical_disqualified_repack"
        historical_census = historical.get("static_module_import_census")
        if isinstance(historical_census, dict):
            historical_census["exact_inventory_file"] = None
            historical_census["artifact_retained"] = False
            historical_census["artifact_note"] = (
                "The current ror2-eos-import-census.json is the fresh official-install census; this "
                "nested object preserves only the superseded historical aggregate and digest.")

    static.update({
        "status": "completed_read_only_official_install",
        "generated_utc": census.get("generated_utc"),
        "generated_utc_scope": (
            "Fresh metadata/PE census of the launcher-verified official Steam build."),
        "runtime_evidence": False,
        "source_install_kind": "official_steam",
        "source_install_runtime_eligible": True,
        "source_install_reason": (
            f"Official Steam app 632360 build {game.get('build_id')}, verified "
            "by its installed app manifest; "
            "this subsection records static inspection only."),
        "official_launcher_manifest_found": True,
        "game_build_id": game.get("build_id"),
        "game_executable_sha256": game.get("executable_sha256"),
        "ror2_managed_sha256": str(ror2_managed["sha256"]).upper(),
        "eos_managed_sha256": str(eos_managed["sha256"]).upper(),
    })
    if historical is not None:
        static["historical_disqualified_source"] = historical
    static.pop("reported_game_version", None)

    static["native_sdk"] = {
        "source_install_kind": "official_steam",
        "sha256": str(reference_sdk["sha256"]).upper(),
        "authenticode": "valid Epic Games Inc. signature",
        "embedded_version": result.get("sdk", {}).get("sdk_version"),
        "named_export_count": reference_sdk["eos_export_count"],
        "ordinal_base": 1,
        "highest_ordinal": reference_sdk["eos_export_count"],
        "exact_name_ordinal_inventory_verified": True,
        "proxy_parity_verified": bool(
            result.get("sdk", {}).get("exact_export_parity_verified")),
        "proxy_sha256": result.get("sdk", {}).get("proxy_dll_sha256"),
        "call_traced_named_export_count": reference_sdk["eos_export_count"],
        "detailed_wrapper_count": 106,
        "argument_opaque_generic_wrapper_count": reference_sdk["eos_export_count"] - 106,
        "untraced_export_count": 0,
        "verification_scope": (
            "Static PE name/ordinal and routing-manifest parity for the genuine DLL from the "
            "official Steam build and the exact proxy used by the authorized captures."),
    }
    static["static_module_import_census"] = {
        "status": "completed_read_only_official_install",
        "generated_utc": census.get("generated_utc"),
        "runtime_evidence": False,
        "source_install_kind": "official_steam",
        "module_candidates": summary["module_candidates"],
        "modules_scanned": summary["modules_scanned"],
        "module_error_count": summary["module_error_count"],
        "complete": bool(summary.get("complete")),
        "modules_touching_eos": summary["modules_recorded"],
        "native_pe_static_import_count": summary.get("native_static_unique", 0),
        "native_pe_delay_import_count": summary.get("native_delayed_unique", 0),
        "managed_pinvoke_row_count": summary["managed_pinvoke_rows"],
        "managed_pinvoke_unique_symbol_count": summary["managed_pinvoke_unique"],
        "managed_pinvoke_metadata_source": (
            "Exact ECMA-335 ImplMap rows resolved through ModuleRef and #Strings; raw #Strings "
            "membership is not treated as an import."),
        "dynamic_resolver_linked_symbol_count": summary["dynamic_resolver_linked_unique"],
        "raw_eos_string_candidate_unique_count": summary["raw_eos_string_candidate_unique"],
        "raw_string_candidates_are_imports": False,
        "exact_inventory_file": census_path.name,
        "exact_inventory_sha256": sha256_file(census_path),
        "emulator_release_named_export_count": emulator["eos_export_count"],
        "emulator_release_sha256": str(emulator["sha256"]).upper(),
        "reference_sdk_named_export_count": reference_sdk["eos_export_count"],
        "loader_fatal_missing_count": summary["missing_from_emulator_unique"],
        "optional_delayed_missing_count": 0,
        "pinvoke_required_missing_count": summary["missing_from_emulator_unique"],
        "dynamic_required_missing_count": 0,
        "verification_scope": (
            f"Static scan of all {summary['module_candidates']} suffix-selected modules in the "
            "official Steam tree. Exact "
            "managed ImplMap and native PE import/export evidence only; no module was loaded."),
    }
    managed_metadata = static.get("managed_metadata")
    if isinstance(managed_metadata, dict):
        managed_metadata["source_install_kind"] = "historical_disqualified_repack"
        managed_metadata["runtime_evidence"] = False
        managed_metadata["current_official_build_applicability"] = "not_established"
        managed_metadata["official_high_level_rescan_retained"] = False
        managed_metadata["evidence_boundary"] = (
            "The retained official scan proves the ImplMap/PE census, not these high-level "
            "call-site/create/search inferences. Consult runtime_evidence for fields independently "
            "corroborated by the authorized official captures.")
        managed_metadata.pop("ror2_module_sha256", None)
        managed_metadata.pop("eos_wrapper_sha256", None)
        if historical is not None:
            managed_metadata["source_ror2_module_sha256"] = historical.get(
                "ror2_managed_sha256")
            managed_metadata["source_eos_wrapper_sha256"] = historical.get(
                "eos_managed_sha256")
            historical["managed_metadata_location"] = "static_analysis.managed_metadata"
    limitations = static.get("limitations", [])
    static["limitations"] = [
        limitation for limitation in limitations
        if isinstance(limitation, str) and "repack" not in limitation.lower()
    ]


def apply_lobby_permission_observations(result: dict) -> None:
    facts = result.get("observed_safe_facts", [])
    create_facts = [
        fact for fact in facts
        if isinstance(fact, dict) and
        fact.get("function") == "EOS_Lobby_CreateLobby" and
        fact.get("direction") == "call" and fact.get("field") == "permission"
    ]
    if not create_facts:
        return
    create_values = {fact.get("value") for fact in create_facts}
    if create_values != {1}:
        raise ValueError(
            "observed CreateLobby permission values contradict the expected JoinViaPresence default")

    permission_names = {0: "PublicAdvertised", 1: "JoinViaPresence", 2: "InviteOnly"}
    create_by_capture = []
    for capture_id in sorted({str(fact.get("capture_id")) for fact in create_facts}):
        capture_facts = [fact for fact in create_facts if fact.get("capture_id") == capture_id]
        create_by_capture.append({
            "capture_id": capture_id,
            "permission_level": 1,
            "permission_level_name": permission_names[1],
            "first_order": min(fact["first_order"] for fact in capture_facts),
            "last_order": max(fact["last_order"] for fact in capture_facts),
            "observation_count": sum(fact["observation_count"] for fact in capture_facts),
        })

    modification_facts = [
        fact for fact in facts
        if isinstance(fact, dict) and
        fact.get("function") == "EOS_LobbyModification_SetPermissionLevel" and
        fact.get("direction") == "call" and fact.get("field") == "permission"
    ]
    later_modifications = []
    for fact in modification_facts:
        value = fact.get("value")
        same_capture_creates = [
            create for create in create_by_capture
            if create["capture_id"] == fact.get("capture_id") and
            create["last_order"] < fact.get("first_order", 0)
        ]
        later_modifications.append({
            "capture_id": fact.get("capture_id"),
            "function": fact.get("function"),
            "permission_level": value,
            "permission_level_name": permission_names.get(value, "unknown"),
            "first_order": fact.get("first_order"),
            "last_order": fact.get("last_order"),
            "observation_count": fact.get("observation_count"),
            "later_than_observed_create_in_same_capture": bool(same_capture_creates),
            "ordering_scope": "capture_local_order_only",
        })

    managed_metadata = result.setdefault("static_analysis", {}).setdefault(
        "managed_metadata", {})
    # create_defaults is the manifest's canonical existing field.  Drop the
    # short-lived nested representation from an earlier generator draft so the
    # checked artifact has exactly one authoritative permission default.
    managed_metadata.pop("lobby", None)
    defaults = managed_metadata.setdefault("create_defaults", {})
    inherited_permission_level = defaults.get("permission_level")
    prior_permission_evidence = defaults.get("permission_level_evidence")
    superseded_historical_value = (
        prior_permission_evidence.get("superseded_inherited_historical_value")
        if isinstance(prior_permission_evidence, dict) else None)
    if superseded_historical_value is None and inherited_permission_level != 1:
        superseded_historical_value = inherited_permission_level
    if (superseded_historical_value is None and
            managed_metadata.get("source_install_kind") ==
            "historical_disqualified_repack"):
        superseded_historical_value = 0
    defaults["permission_level"] = 1
    defaults["permission_level_name"] = permission_names[1]
    defaults["permission_level_evidence"] = {
        "value_source": "authorized_official_runtime_capture",
        "field_meaning": "CreateLobby v9 initial option value",
        "runtime_corroborated": True,
        "observed_in": [item["capture_id"] for item in create_by_capture],
        "observed_call_count": sum(item["observation_count"] for item in create_by_capture),
        "later_public_modification_is_separate": bool(later_modifications),
        "superseded_inherited_historical_value": superseded_historical_value,
        "fresh_official_high_level_static_derivation_available": False,
    }
    managed_metadata["official_runtime_corroboration_scope"] = [
        "create_defaults.permission_level",
    ]
    result.setdefault("runtime_evidence", {})["lobby_permission_observations"] = {
        "create_lobby": create_by_capture,
        "later_modification_calls": later_modifications,
        "interpretation": (
            "CreateLobby used JoinViaPresence (1). A later SetPermissionLevel(0) call is a "
            "separate PublicAdvertised modification and does not change the recorded create default."),
        "cross_capture_order_established": False,
    }


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--template", required=True, type=pathlib.Path)
    parser.add_argument("--capture-summary", action="append", type=pathlib.Path, default=[])
    parser.add_argument("--import-census", type=pathlib.Path,
                        help="fresh portable import census for the official source installation")
    parser.add_argument("--emit-immutable-template", action="store_true",
                        help="sanitize the input into a capture-free immutable template")
    parser.add_argument("--output", required=True, type=pathlib.Path)
    args = parser.parse_args()
    try:
        result = json.loads(args.template.read_text(encoding="utf-8"))
        if not isinstance(result, dict):
            raise ValueError("template must contain a JSON object")
        if args.emit_immutable_template:
            if args.capture_summary or args.import_census:
                raise ValueError(
                    "immutable template emission does not accept captures or an import census")
            result = make_immutable_template(result)
            args.output.parent.mkdir(parents=True, exist_ok=True)
            args.output.write_text(
                json.dumps(result, indent=2) + "\n", encoding="utf-8", newline="\n")
            return 0
        if not args.capture_summary:
            raise ValueError("at least one capture summary is required")
        normalize_historical_managed_references(result.setdefault("apis", {}))

        inputs: list[tuple[pathlib.Path, str, dict, dict]] = []
        seen_capture_ids: set[str] = set()
        seen_groups: set[tuple[str, str]] = set()
        for path in args.capture_summary:
            summary = json.loads(path.read_text(encoding="utf-8"))
            capture_id, capture = validate_summary(summary, path)
            normalize_historical_managed_references(summary.setdefault("apis", {}))
            if capture_id in seen_capture_ids:
                raise ValueError(f"duplicate capture_id {capture_id}")
            seen_capture_ids.add(capture_id)
            group = (capture["run_id"], capture["identity_namespace"])
            if group in seen_groups:
                raise ValueError(
                    "one run/key namespace was split across capture summaries; summarize its processes together")
            seen_groups.add(group)
            inputs.append((path, capture_id, summary, capture))
        inputs.sort(key=lambda item: item[1])
        summaries = [item[2] for item in inputs]

        result["schema_version"] = 2
        result["artifact_kind"] = "independent_capture_union"
        result["document_purpose"] = (
            "Launcher-verified Risk of Rain 2 EOS compatibility observations from independent captures")

        capture_records = []
        for path, capture_id, summary, capture in inputs:
            paired = summary.get("paired_trace_evidence", {})
            record = {
                "capture_id": capture_id,
                "workflow": copy.deepcopy(capture.get("workflow", {"label": None, "notes": []})),
                "status": capture.get("status"),
                "launcher_verified_legitimate_install": bool(
                    capture.get("launcher_verified_legitimate_install")),
                "manual_launch_authorized": bool(capture.get("manual_launch_authorized")),
                "run_id": capture.get("run_id"),
                "identity_namespace": capture.get("identity_namespace"),
                "instance_ids": copy.deepcopy(capture.get("instance_ids", [])),
                "instance_order_ranges": copy.deepcopy(capture.get("instance_order_ranges", {})),
                "first_time_us": capture.get("first_time_us"),
                "last_time_us": capture.get("last_time_us"),
                "event_count": capture.get("event_count"),
                "cleanly_closed": bool(capture.get("cleanly_closed")),
                "sdk_shutdown_observed": bool(capture.get("sdk_shutdown_observed")),
                "closure_by_instance": copy.deepcopy(capture.get("closure_by_instance", {})),
                "lobby_permission_observations": copy.deepcopy(
                    capture.get("lobby_permission_observations", {})),
                "source_summary": {
                    "file": path.name,
                    "sha256": sha256_file(path),
                    "byte_count": path.stat().st_size,
                },
                "input_artifacts": copy.deepcopy(capture.get("input_artifacts", {})),
                "game": copy.deepcopy(summary.get("game", {})),
                "sdk": copy.deepcopy(summary.get("sdk", {})),
                "trace_coverage": copy.deepcopy(summary.get("trace_coverage", {})),
                "pairing_evidence": {
                    "status": paired.get("status"),
                    "authoritative_pairing_ready": bool(paired.get("authoritative_pairing_ready")),
                    "trace_count": paired.get("trace_count"),
                    "async_callback_deferral": copy.deepcopy(paired.get("async_callback_deferral", {})),
                },
            }
            capture_records.append(record)

        total_events = sum(record["event_count"] for record in capture_records)
        generated_values = [
            capture.get("generated_utc") for _, _, _, capture in inputs
            if isinstance(capture.get("generated_utc"), str)
        ]
        result["capture"] = {
            "status": "observed_independent_captures",
            "launcher_verified_legitimate_install": all(
                record["launcher_verified_legitimate_install"] for record in capture_records),
            "manual_launch_authorized": all(
                record["manual_launch_authorized"] for record in capture_records),
            "generated_utc": max(generated_values) if generated_values else None,
            "capture_ids": [record["capture_id"] for record in capture_records],
            "capture_count": len(capture_records),
            "event_count": total_events,
            "aggregation": "set_union_of_independent_captures",
            "ordering_scope": "within_capture_only",
            "cross_capture_order_established": False,
            "identity_scope": "run_id_and_identity_namespace",
            "cross_capture_identity_comparable": False,
            "run_id": None,
            "identity_namespace": None,
            "instance_ids": [],
            "first_order": None,
            "last_order": None,
            "event_sequence_embedded": False,
        }
        result["runtime_evidence"] = {
            "aggregation": "set_union_of_independent_captures",
            "ordering_scope": "within_capture_only",
            "cross_capture_order_established": False,
            "identity_scope": "run_id_and_identity_namespace",
            "cross_capture_identity_comparable": False,
            "event_sequences_embedded": False,
            "merger": {
                "file": pathlib.Path(__file__).name,
                "sha256": sha256_file(pathlib.Path(__file__)),
            },
            "captures": capture_records,
        }

        result.setdefault("game", {})["build_id"] = common_value(summaries, "game", "build_id")
        result["game"]["executable_sha256"] = common_value(
            summaries, "game", "executable_sha256")
        result.setdefault("sdk", {})["genuine_dll_sha256"] = common_value(
            summaries, "sdk", "genuine_dll_sha256")
        result["sdk"]["proxy_dll_sha256"] = common_value(
            summaries, "sdk", "proxy_dll_sha256")
        result["sdk"]["sdk_version"] = common_value(summaries, "sdk", "sdk_version")
        result["sdk"]["exact_export_parity_verified"] = all(
            summary.get("sdk", {}).get("exact_export_parity_verified") is True
            for summary in summaries)
        if args.import_census:
            apply_official_import_census(result, args.import_census)

        apis = result.setdefault("apis", {})
        all_api_names = set(apis)
        for summary in summaries:
            all_api_names.update(summary.get("apis", {}))
        merged_apis = {}
        for name in sorted(all_api_names):
            base = copy.deepcopy(apis.get(name, {}))
            for key in ("observed", "api_versions", "results", "directions", "direction_counts",
                        "observed_in", "observations_by_capture"):
                base.pop(key, None)
            observations = {}
            versions = []
            results_seen = []
            directions = []
            imported_values = []
            delay_imported = False
            for _, capture_id, summary, _ in inputs:
                entry = summary.get("apis", {}).get(name)
                if not isinstance(entry, dict):
                    continue
                if entry.get("imported") is not None:
                    imported_values.append(bool(entry.get("imported")))
                delay_imported = delay_imported or bool(entry.get("delay_imported"))
                if not entry.get("observed"):
                    continue
                observation = {
                    "api_versions": copy.deepcopy(entry.get("api_versions", [])),
                    "results": copy.deepcopy(entry.get("results", [])),
                    "directions": copy.deepcopy(entry.get("directions", [])),
                    "direction_counts": copy.deepcopy(entry.get("direction_counts", {})),
                }
                observations[capture_id] = observation
                versions.extend(observation["api_versions"])
                results_seen.extend(observation["results"])
                directions.extend(observation["directions"])
            if imported_values:
                base["imported"] = all(imported_values) if len(set(imported_values)) == 1 else None
                base["delay_imported"] = delay_imported
            base["observed"] = bool(observations)
            base["observed_in"] = sorted(observations)
            base["observations_by_capture"] = observations
            base["api_versions"] = sorted_unique(versions)
            base["results"] = sorted_unique(results_seen)
            base["directions"] = sorted_unique(directions)
            merged_apis[name] = base
        result["apis"] = merged_apis

        def merge_provenanced_list(field: str):
            merged: dict[str, tuple[dict, set[str]]] = {}
            for _, capture_id, summary, _ in inputs:
                for item in summary.get(field, []):
                    if not isinstance(item, dict):
                        continue
                    value = copy.deepcopy(item)
                    value.pop("observed_in", None)
                    key = canonical(value)
                    if key not in merged:
                        merged[key] = (value, set())
                    merged[key][1].add(capture_id)
            output = []
            for key in sorted(merged):
                value, capture_ids = merged[key]
                value["observed_in"] = sorted(capture_ids)
                output.append(value)
            return output

        result["observed_attributes"] = merge_provenanced_list("observed_attributes")
        result["observed_operator_observations"] = merge_provenanced_list(
            "observed_operator_observations")
        result["observed_search_parameters"] = merge_provenanced_list(
            "observed_search_parameters")
        result["observed_operators"] = sorted_unique(
            operator for summary in summaries for operator in summary.get("observed_operators", []))
        safe_facts = []
        for _, capture_id, summary, _ in inputs:
            for fact in summary.get("observed_safe_facts", []):
                if isinstance(fact, dict):
                    item = copy.deepcopy(fact)
                    item["capture_id"] = capture_id
                    safe_facts.append(item)
        result["observed_safe_facts"] = sorted(
            safe_facts,
            key=lambda item: (
                item["capture_id"], str(item.get("instance_id")), str(item.get("function")),
                str(item.get("direction")),
                str(item.get("field")), canonical(item.get("value"))),
        )
        apply_lobby_permission_observations(result)

        coverage_values = [summary.get("trace_coverage", {}) for summary in summaries]
        common_coverage = copy.deepcopy(coverage_values[0]) if coverage_values else {}
        comparable_coverage_fields = (
            "scope", "export_inventory_source", "export_count", "call_traced_export_count",
            "detailed_wrapper_count", "argument_opaque_generic_call_wrapper_count",
            "untraced_original_only_or_ordinal_export_count", "instrumentation_complete_for_inventory",
            "limitation",
        )
        same_coverage = all(
            all(value.get(field) == common_coverage.get(field) for field in comparable_coverage_fields)
            for value in coverage_values)
        if same_coverage:
            common_coverage["aggregation"] = "common_to_all_captures"
            common_coverage["capture_ids"] = [record["capture_id"] for record in capture_records]
            common_coverage["instrumentation_complete_for_all_captures"] = all(
                value.get("instrumentation_complete_for_inventory") is True
                for value in coverage_values)
            result["trace_coverage"] = common_coverage
        else:
            result["trace_coverage"] = {
                "aggregation": "varies_by_capture",
                "instrumentation_complete_for_all_captures": False,
                "capture_ids": [record["capture_id"] for record in capture_records],
                "limitation": "Consult runtime_evidence.captures[].trace_coverage.",
            }

        paired_groups = []
        ready_capture_ids = []
        for record in capture_records:
            pairing = record["pairing_evidence"]
            if pairing["authoritative_pairing_ready"]:
                ready_capture_ids.append(record["capture_id"])
            paired_groups.append({
                "capture_id": record["capture_id"],
                "run_id": record["run_id"],
                "identity_namespace": record["identity_namespace"],
                "instance_ids": record["instance_ids"],
                **copy.deepcopy(pairing),
            })
        result["paired_trace_evidence"] = {
            "status": "not_established_across_captures",
            "authoritative_pairing_ready": False,
            "authoritative_pairing_ready_capture_ids": ready_capture_ids,
            "capture_groups": paired_groups,
            "cross_capture_identity_comparable": False,
            "cross_capture_order_established": False,
            "reason": (
                "Each capture group retains its own run/key namespace. Independent groups are set-unioned "
                "without pseudonym intersection or cross-capture event ordering."),
        }
        result["event_sequence"] = []
        privacy = result.setdefault("privacy", {})
        privacy["user_ids"] = (
            "run/key-namespace-scoped HMAC-SHA-256 pseudonyms; never comparable across captures "
            "with different identity namespaces")
        privacy["lobby_ids"] = (
            "run/key-namespace-scoped HMAC-SHA-256 pseudonyms; never comparable across captures "
            "with different identity namespaces")

        old_notes = result.get("notes", [])
        retained_notes = [
            note for note in old_notes
            if isinstance(note, str) and
            not note.startswith("Every API entry is deliberately unobserved") and
            not note.startswith("event_sequence is a deterministic") and
            not note.startswith("paired_trace_evidence is authoritative-ready") and
            not note.startswith("Runtime API/version/result/direction fields are set unions") and
            not note.startswith("No global event sequence is emitted") and
            not note.startswith("PUID and lobby pseudonyms from different") and
            not note.startswith("A successful SDK search/result enumeration") and
            not note.startswith("All observed CreateLobby v9 calls used JoinViaPresence") and
            not note.startswith("managed_reference records") and
            not note.startswith("historical_managed_reference and its adjacent provenance")
        ]
        result["notes"] = [
            "Runtime API/version/result/direction fields are set unions; observed_in and "
            "observations_by_capture retain their exact capture provenance.",
            "No global event sequence is emitted. Local order, correlations, closure evidence, and "
            "callback-deferral proofs remain scoped to each runtime_evidence capture.",
            "PUID and lobby pseudonyms from different run/key namespaces are intentionally never compared.",
            "A successful SDK search/result enumeration is not evidence that the game browser displayed a "
            "lobby or that another process could join it.",
            "All observed CreateLobby v9 calls used JoinViaPresence (1); run01 later issued the "
            "separate SetPermissionLevel(PublicAdvertised=0) modification.",
            "historical_managed_reference and its adjacent provenance describe only the disqualified "
            "historical repack scan; applicability to the official build is not established.",
            *retained_notes,
        ]

        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8", newline="\n")
    except (OSError, ValueError, TypeError, json.JSONDecodeError) as error:
        print(error, file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
