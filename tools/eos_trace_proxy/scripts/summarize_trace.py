#!/usr/bin/env python3
"""Merge one or more proxy JSONL traces and static imports into a compatibility manifest."""

from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import pathlib
import re
import sys


CAPTURE_LABEL = re.compile(r"[A-Za-z0-9._-]{1,64}")
IDENTITY_NAMESPACE = re.compile(r"identity#[0-9a-f]{32}")
STABLE_PSEUDONYM = re.compile(r"(?:puid|lobby)#[0-9a-f]{32}")
SAFE_IDENTIFIER_FIELDS = {
    "lobby_id": "lobby",
    "target_user": "puid",
    "owner_user": "puid",
    "member_user": "puid",
}
SAFE_SCALAR_FIELDS = {
    "allow_invites",
    "available_slots",
    "count",
    "handle_returned",
    "index",
    "info_ApiVersion",
    "max_members",
    "max_results",
    "permission",
    "presence",
    "visibility",
}
SHA256 = re.compile(r"[0-9a-fA-F]{64}")
HISTORICAL_MANAGED_REFERENCE_PROVENANCE = {
    "source_install_kind": "historical_disqualified_repack",
    "source_ror2_module_sha256":
        "588266C417D7C6DA7D6F0ACBFAEA0DB94213765E8BCA99E4DCAA47873CDAC3FE",
    "current_official_build_applicability": "not_established",
    "runtime_evidence": False,
}


def sorted_unique(values):
    return sorted(set(values), key=lambda item: str(item))


def safe_int(value):
    return value if isinstance(value, int) and not isinstance(value, bool) else None


def safe_function(value):
    if isinstance(value, str) and re.fullmatch(r"EOS_[A-Za-z0-9_]+", value):
        return value
    if value in {"LoadOriginal", "GetProcAddress"}:
        return value
    return "unknown"


def safe_direction(value):
    return value if value in {
        "call", "return", "callback", "notification", "proxy_error", "proxy_lifecycle"
    } else "unknown"


def capture_label(value):
    return value if isinstance(value, str) and CAPTURE_LABEL.fullmatch(value) else None


def stable_pseudonym(value, prefix):
    if not isinstance(value, str) or not STABLE_PSEUDONYM.fullmatch(value):
        return None
    return value if value.startswith(prefix + "#") else None


def sha256_file(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest().upper()


def checked_sha256(value, label):
    if value is None:
        return None
    if not isinstance(value, str) or not SHA256.fullmatch(value):
        raise ValueError(f"{label} must be a 64-character SHA-256 digest")
    return value.upper()


def normalized_generated_utc(value):
    if value is None:
        return dt.datetime.now(dt.timezone.utc).isoformat()
    if not isinstance(value, str):
        raise ValueError("generated UTC must be an ISO-8601 string")
    try:
        parsed = dt.datetime.fromisoformat(value.replace("Z", "+00:00"))
    except ValueError as error:
        raise ValueError("generated UTC must be a valid ISO-8601 timestamp") from error
    if parsed.tzinfo is None:
        raise ValueError("generated UTC must include a timezone")
    return parsed.astimezone(dt.timezone.utc).isoformat()


def normalize_historical_managed_references(apis):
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


def trace_coverage_limitation(source, counts):
    if source != "original_dll":
        return "A header-derived inventory does not establish coverage of the exact genuine DLL."
    limitations = []
    generic_count = counts["generic_call_wrapper_count"]
    detailed_count = counts["detailed_wrapper_count"]
    untraced_count = counts["untraced_forwarder_count"]
    if generic_count:
        limitations.append(
            f"{generic_count} generic routes are argument-opaque and record invocation only; "
            f"only the {detailed_count} detailed wrappers can record structured arguments, "
            "ApiVersion values, return data, or callback data.")
    if untraced_count:
        limitations.append(
            f"{untraced_count} exact-original exports remain untraced native forwarders.")
    return " ".join(limitations) or None


def apply_capture_permission_observations(result, capture_id, facts):
    create_facts = [
        fact for fact in facts
        if fact.get("function") == "EOS_Lobby_CreateLobby" and
        fact.get("direction") == "call" and fact.get("field") == "permission"
    ]
    if not create_facts:
        return
    if {fact.get("value") for fact in create_facts} != {1}:
        raise ValueError("observed CreateLobby permission is not JoinViaPresence (1)")
    modification_facts = [
        fact for fact in facts
        if fact.get("function") == "EOS_LobbyModification_SetPermissionLevel" and
        fact.get("direction") == "call" and fact.get("field") == "permission"
    ]
    managed_metadata = result.setdefault("static_analysis", {}).setdefault(
        "managed_metadata", {})
    # create_defaults is the manifest's canonical existing field.  Remove the
    # short-lived nested representation emitted by an earlier generator draft
    # so a regenerated artifact cannot retain two contradictory defaults.
    managed_metadata.pop("lobby", None)
    defaults = managed_metadata.setdefault("create_defaults", {})
    prior_evidence = defaults.get("permission_level_evidence")
    superseded = (
        prior_evidence.get("superseded_inherited_historical_value")
        if isinstance(prior_evidence, dict) else None)
    defaults["permission_level"] = 1
    defaults["permission_level_name"] = "JoinViaPresence"
    defaults["permission_level_evidence"] = {
        "value_source": "authorized_official_runtime_capture",
        "field_meaning": "CreateLobby v9 initial option value",
        "runtime_corroborated": True,
        "observed_in": [capture_id] if capture_id else [],
        "observed_call_count": sum(fact["observation_count"] for fact in create_facts),
        "later_public_modification_is_separate": bool(modification_facts),
        "superseded_inherited_historical_value": 0 if superseded is None else superseded,
        "fresh_official_high_level_static_derivation_available": False,
    }
    managed_metadata["official_runtime_corroboration_scope"] = [
        "create_defaults.permission_level",
    ]
    result.setdefault("capture", {})["lobby_permission_observations"] = {
        "create_permission_level": 1,
        "create_permission_level_name": "JoinViaPresence",
        "create_call_count": sum(fact["observation_count"] for fact in create_facts),
        "later_permission_modifications": [
            {
                "permission_level": fact.get("value"),
                "permission_level_name": (
                    "PublicAdvertised" if fact.get("value") == 0 else "unknown"),
                "first_order": fact.get("first_order"),
                "last_order": fact.get("last_order"),
                "observation_count": fact.get("observation_count"),
            }
            for fact in modification_facts
        ],
        "ordering_scope": "capture_local_order_only",
    }


def validate_proxy_export_inventory(inventory):
    if not isinstance(inventory, dict):
        raise ValueError("proxy export inventory must contain a JSON object")
    if inventory.get("schema_version") != 1:
        raise ValueError("proxy export inventory has an unsupported schema version")

    source = inventory.get("source")
    if source not in {"original_dll", "vendored_headers"}:
        raise ValueError("proxy export inventory has an invalid source")
    if source == "original_dll":
        source_sha256 = inventory.get("source_sha256")
        if not isinstance(source_sha256, str) or not re.fullmatch(r"[0-9a-fA-F]{64}", source_sha256):
            raise ValueError("original-derived proxy export inventory is missing a SHA-256 digest")

    numeric_fields = (
        "export_count", "wrapped_count", "detailed_wrapper_count",
        "generic_call_wrapper_count", "untraced_forwarder_count",
    )
    counts = {field: safe_int(inventory.get(field)) for field in numeric_fields}
    if any(value is None or value < 0 for value in counts.values()):
        raise ValueError("proxy export inventory has invalid coverage counts")

    exports = inventory.get("exports")
    if not isinstance(exports, list):
        raise ValueError("proxy export inventory must contain an exports array")
    if counts["export_count"] != len(exports):
        raise ValueError("proxy export inventory export_count does not match its exports array")

    traced_modes = {"detailed", "generic_call"}
    seen_exports = set()
    seen_ordinals = set()
    observed_counts = {"detailed": 0, "generic_call": 0, "forwarder_untraced": 0}
    for index, exported in enumerate(exports):
        if not isinstance(exported, dict):
            raise ValueError(f"proxy export inventory entry {index} must be a JSON object")
        name = exported.get("name")
        ordinal = exported.get("ordinal")
        if name is not None and not isinstance(name, str):
            raise ValueError(f"proxy export inventory entry {index} has an invalid name")
        if ordinal is not None and (safe_int(ordinal) is None or ordinal <= 0):
            raise ValueError(f"proxy export inventory entry {index} has an invalid ordinal")
        if source == "original_dll" and ordinal is None:
            raise ValueError(f"proxy export inventory entry {index} is missing its original ordinal")
        if source == "vendored_headers" and ordinal is not None:
            raise ValueError(f"header-derived proxy export inventory entry {index} unexpectedly has an ordinal")

        key = (name, ordinal)
        if key in seen_exports:
            raise ValueError(f"proxy export inventory contains duplicate export {key!r}")
        seen_exports.add(key)
        if source == "original_dll":
            if ordinal in seen_ordinals:
                raise ValueError("proxy export inventory contains aliases sharing an ordinal")
            seen_ordinals.add(ordinal)

        trace_mode = exported.get("trace_mode")
        if trace_mode not in observed_counts:
            raise ValueError(f"proxy export inventory entry {index} has an invalid trace_mode")
        observed_counts[trace_mode] += 1
        expected_wrapped = trace_mode in traced_modes
        if exported.get("wrapped") is not expected_wrapped:
            raise ValueError(f"proxy export inventory entry {index} has inconsistent wrapped state")
        forwarder = exported.get("forwarder")
        if expected_wrapped:
            if name is None or not re.fullmatch(r"EOS_[A-Za-z0-9_]+", name):
                raise ValueError(f"proxy export inventory entry {index} has an invalid traced name")
            if forwarder is not None:
                raise ValueError(f"proxy export inventory entry {index} traces through a forwarder")
        elif not isinstance(forwarder, str) or not forwarder:
            raise ValueError(f"proxy export inventory entry {index} is missing its forwarder target")

    expected_counts = {
        "detailed_wrapper_count": observed_counts["detailed"],
        "generic_call_wrapper_count": observed_counts["generic_call"],
        "untraced_forwarder_count": observed_counts["forwarder_untraced"],
        "wrapped_count": observed_counts["detailed"] + observed_counts["generic_call"],
    }
    for field, expected in expected_counts.items():
        if counts[field] != expected:
            raise ValueError(f"proxy export inventory {field} does not match its export modes")
    if counts["wrapped_count"] + counts["untraced_forwarder_count"] != counts["export_count"]:
        raise ValueError("proxy export inventory coverage counts are incomplete")
    return source, counts


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--template", required=True, type=pathlib.Path)
    parser.add_argument("--trace", required=True, type=pathlib.Path, action="append",
                        help="proxy JSONL trace; repeat once per process for paired evidence")
    parser.add_argument("--imports", type=pathlib.Path,
                        help="JSON produced by pe_imports.py --json --dll EOSSDK-Win64-Shipping.dll")
    parser.add_argument("--proxy-exports", type=pathlib.Path,
                        help="proxy-exports.json generated from the exact original DLL")
    parser.add_argument("--capture-id",
                        help="stable label for this capture group (one run/key namespace)")
    parser.add_argument("--workflow-label",
                        help="operator-supplied workflow label; never inferred from trace contents")
    parser.add_argument("--workflow-note", action="append", default=[],
                        help="operator-supplied factual workflow note; repeat as needed")
    parser.add_argument("--launcher-verified-legitimate-install", action="store_true",
                        help="record an independently established official-launcher verification")
    parser.add_argument("--manual-launch-authorized", action="store_true",
                        help="record the owner's explicit authorization for this capture")
    parser.add_argument("--game-build-id",
                        help="independently recorded game/launcher build identifier")
    parser.add_argument("--game-executable-sha256",
                        help="independently recorded game executable SHA-256")
    parser.add_argument("--genuine-dll-sha256",
                        help="independently recorded genuine EOS DLL SHA-256")
    parser.add_argument("--proxy-dll-sha256",
                        help="independently recorded deployed proxy DLL SHA-256")
    parser.add_argument("--sdk-version",
                        help="independently recorded genuine EOS SDK version")
    parser.add_argument("--exact-export-parity-verified", action="store_true",
                        help="record independently completed exact export-parity verification")
    parser.add_argument("--require-ready-metadata", action="store_true",
                        help="require ready run/instance/key metadata even for one trace")
    parser.add_argument("--compact", action="store_true",
                        help="omit the full event timeline while retaining compact facts and proofs")
    parser.add_argument("--generated-utc",
                        help="fixed ISO-8601 artifact-generation time for reproducible output")
    parser.add_argument("--output", required=True, type=pathlib.Path)
    args = parser.parse_args()
    try:
        if args.capture_id is not None and capture_label(args.capture_id) is None:
            raise ValueError("capture_id contains invalid characters or is too long")
        game_executable_sha256 = checked_sha256(
            args.game_executable_sha256, "game executable SHA-256")
        genuine_dll_sha256 = checked_sha256(args.genuine_dll_sha256, "genuine DLL SHA-256")
        proxy_dll_sha256 = checked_sha256(args.proxy_dll_sha256, "proxy DLL SHA-256")
        template_sha256 = sha256_file(args.template)
        result = json.loads(args.template.read_text(encoding="utf-8"))
        if not isinstance(result, dict):
            raise ValueError("template must contain a JSON object")
        result["schema_version"] = 2
        result["artifact_kind"] = "capture_summary"
        result["document_purpose"] = "Risk of Rain 2 EOS observations from one run/key capture group"
        result.pop("runtime_evidence", None)
        capture = {
            "status": "not_run",
            "launcher_verified_legitimate_install": False,
            "manual_launch_authorized": False,
        }
        result["capture"] = capture
        apis = result.setdefault("apis", {})
        normalize_historical_managed_references(apis)
        for entry in apis.values():
            entry["observed"] = False
            entry["api_versions"] = []
            entry["results"] = []
            entry["directions"] = []
            entry["direction_counts"] = {}
            entry.pop("observed_in", None)
            entry.pop("observations_by_capture", None)

        capture["generated_utc"] = normalized_generated_utc(args.generated_utc)
        capture["capture_id"] = args.capture_id
        capture["workflow"] = {
            "label": args.workflow_label,
            "notes": list(args.workflow_note),
        }
        if args.launcher_verified_legitimate_install:
            capture["launcher_verified_legitimate_install"] = True
        if args.manual_launch_authorized:
            capture["manual_launch_authorized"] = True
        capture["trace_file"] = args.trace[0].name if len(args.trace) == 1 else None
        capture["trace_files"] = [path.name for path in args.trace]
        capture["input_artifacts"] = {
            "template": {
                "file": args.template.name,
                "sha256": template_sha256,
            },
            "summarizer": {
                "file": pathlib.Path(__file__).name,
                "sha256": sha256_file(pathlib.Path(__file__)),
            },
            "traces": [],
            "imports": None,
            "proxy_exports": None,
        }
        game = result.setdefault("game", {})
        sdk = result.setdefault("sdk", {})
        if args.game_build_id is not None:
            game["build_id"] = args.game_build_id
        if game_executable_sha256 is not None:
            game["executable_sha256"] = game_executable_sha256
        if genuine_dll_sha256 is not None:
            sdk["genuine_dll_sha256"] = genuine_dll_sha256
        if proxy_dll_sha256 is not None:
            sdk["proxy_dll_sha256"] = proxy_dll_sha256
        if args.sdk_version is not None:
            sdk["sdk_version"] = args.sdk_version
        if args.exact_export_parity_verified:
            sdk["exact_export_parity_verified"] = True
        proxy_exports = None
        coverage = {
            "scope": "no exact proxy export inventory supplied",
            "export_inventory_file": None,
            "export_inventory_source": None,
            "export_count": None,
            "call_traced_export_count": None,
            "detailed_wrapper_count": None,
            "argument_opaque_generic_call_wrapper_count": None,
            "untraced_original_only_or_ordinal_export_count": None,
            "instrumentation_complete_for_inventory": False,
            "limitation": "Provide the original-derived proxy export inventory to verify coverage; "
                          "unnamed ordinal exports cannot be attributed by an ABI name.",
        }
        if args.proxy_exports:
            proxy_exports = json.loads(args.proxy_exports.read_text(encoding="utf-8"))
            inventory_source, inventory_counts = validate_proxy_export_inventory(proxy_exports)
            capture["input_artifacts"]["proxy_exports"] = {
                "file": args.proxy_exports.name,
                "sha256": sha256_file(args.proxy_exports),
                "source_sha256": (
                    checked_sha256(proxy_exports.get("source_sha256"),
                                   "proxy export inventory source SHA-256")
                    if proxy_exports.get("source_sha256") is not None else None),
            }
            export_count = inventory_counts["export_count"]
            wrapped_count = inventory_counts["wrapped_count"]
            untraced_count = inventory_counts["untraced_forwarder_count"]
            coverage.update({
                "scope": (
                    "all named exports in the exact original DLL name-and-ordinal inventory"
                    if inventory_source == "original_dll" else
                    "named exports declared by the vendored EOS headers only"),
                "export_inventory_file": args.proxy_exports.name,
                "export_inventory_source": inventory_source if isinstance(inventory_source, str) else None,
                "export_count": export_count,
                "call_traced_export_count": wrapped_count,
                "detailed_wrapper_count": inventory_counts["detailed_wrapper_count"],
                "argument_opaque_generic_call_wrapper_count":
                    inventory_counts["generic_call_wrapper_count"],
                "untraced_original_only_or_ordinal_export_count": untraced_count,
                "instrumentation_complete_for_inventory": (
                    inventory_source == "original_dll" and untraced_count == 0 and
                    wrapped_count == export_count),
                "limitation": trace_coverage_limitation(
                    inventory_source, inventory_counts),
            })
            inventory_source_sha256 = capture["input_artifacts"]["proxy_exports"]["source_sha256"]
            if (genuine_dll_sha256 is not None and inventory_source_sha256 is not None and
                    genuine_dll_sha256 != inventory_source_sha256):
                raise ValueError("genuine DLL SHA-256 does not match the proxy export inventory source")
            if (args.exact_export_parity_verified and
                    not coverage["instrumentation_complete_for_inventory"]):
                raise ValueError("exact export parity cannot be recorded for an incomplete inventory")
        result["trace_coverage"] = coverage
        result["observed_attributes"] = []
        result["observed_operators"] = []
        result["observed_operator_observations"] = []
        result["observed_search_parameters"] = []
        result["observed_safe_facts"] = []
        result["event_sequence"] = []

        attributes: list[dict[str, object]] = []
        operators: list[int] = []
        operator_observations: list[dict[str, object]] = []
        search_parameters: list[dict[str, object]] = []
        safe_facts: dict[str, dict[str, object]] = {}
        timeline: list[tuple[tuple[object, ...], int, dict[str, object]]] = []
        correlation_events: dict[str, list[dict[str, object]]] = {}
        event_count = 0
        paired_requested = len(args.trace) > 1
        seen_event_ids: set[str] = set()
        trace_instances: list[str] = []
        run_ids: set[str] = set()
        identity_namespaces: set[str] = set()
        instance_order_ranges: dict[str, dict[str, int]] = {}
        pseudonyms_by_instance: dict[str, set[str]] = {}
        unavailable_pseudonym_count = 0
        trace_sources: list[dict[str, object]] = []
        all_times: list[int] = []
        closure_by_instance: dict[str, dict[str, object]] = {}
        strict_metadata = paired_requested or args.require_ready_metadata

        for trace_index, trace_path in enumerate(args.trace):
            seen_orders: set[int] = set()
            seen_times: list[int] = []
            file_run_id = None
            file_instance_id = None
            file_identity_namespace = None
            file_event_count = 0
            for line_number, line in enumerate(trace_path.read_text(encoding="utf-8").splitlines(), 1):
                if not line.strip():
                    continue
                location = f"{trace_path.name}:{line_number}"
                try:
                    event = json.loads(line)
                except json.JSONDecodeError as error:
                    raise ValueError(f"invalid JSONL event at {location}: {error.msg}") from error
                if not isinstance(event, dict):
                    raise ValueError(f"invalid JSONL event at {location}: expected an object")
                event_count += 1
                file_event_count += 1
                order = safe_int(event.get("order"))
                if order is None or order <= 0 or order in seen_orders:
                    raise ValueError(
                        f"invalid JSONL event at {location}: order must be unique and positive within a trace")
                seen_orders.add(order)

                function = safe_function(event.get("function"))
                direction = safe_direction(event.get("direction"))
                if function == "unknown" or direction == "unknown":
                    raise ValueError(f"invalid JSONL event at {location}: unknown function or direction")
                for field in ("ApiVersion", "request_order", "result", "time_us"):
                    if event.get(field) is not None and safe_int(event.get(field)) is None:
                        raise ValueError(f"invalid JSONL event at {location}: {field} must be numeric or null")
                time_us = safe_int(event.get("time_us"))
                if time_us is not None and time_us <= 0:
                    raise ValueError(f"invalid JSONL event at {location}: time_us must be positive")
                if time_us is not None:
                    seen_times.append(time_us)
                    all_times.append(time_us)

                run_id = capture_label(event.get("run_id"))
                instance_id = capture_label(event.get("instance_id"))
                namespace_value = event.get("identity_namespace")
                identity_namespace = (
                    namespace_value if isinstance(namespace_value, str) and
                    IDENTITY_NAMESPACE.fullmatch(namespace_value) else None)
                pairing_ready = event.get("pairing_ready")
                if pairing_ready is not None and not isinstance(pairing_ready, bool):
                    raise ValueError(f"invalid JSONL event at {location}: pairing_ready must be boolean")
                if event.get("run_id") is not None and run_id is None:
                    raise ValueError(f"invalid JSONL event at {location}: invalid run_id")
                if event.get("instance_id") is not None and instance_id is None:
                    raise ValueError(f"invalid JSONL event at {location}: invalid instance_id")
                if namespace_value is not None and identity_namespace is None:
                    raise ValueError(f"invalid JSONL event at {location}: invalid identity_namespace")
                if strict_metadata and (
                    run_id is None or instance_id is None or identity_namespace is None or
                    pairing_ready is not True or time_us is None
                ):
                    raise ValueError(
                        f"strict trace event at {location} lacks ready run/instance/identity metadata or time_us")

                for current, expected, label in (
                    (run_id, file_run_id, "run_id"),
                    (instance_id, file_instance_id, "instance_id"),
                    (identity_namespace, file_identity_namespace, "identity_namespace"),
                ):
                    if expected is not None and current != expected:
                        raise ValueError(f"trace {trace_path.name} changes {label} mid-capture")
                file_run_id = file_run_id or run_id
                file_instance_id = file_instance_id or instance_id
                file_identity_namespace = file_identity_namespace or identity_namespace

                event_id = event.get("event_id")
                correlation_id = event.get("correlation_id")
                request_order = safe_int(event.get("request_order"))
                if strict_metadata and direction in {"return", "callback", "notification"} and request_order is None:
                    raise ValueError(
                        f"strict trace event at {location} lacks the initiating request_order")
                expected_event_id = (
                    f"{run_id}/{instance_id}:{order}" if run_id and instance_id else None)
                expected_correlation = (
                    expected_event_id if direction == "call" else
                    f"{run_id}/{instance_id}:{request_order}"
                    if run_id and instance_id and request_order is not None else None)
                if event_id is not None and not isinstance(event_id, str):
                    raise ValueError(f"invalid JSONL event at {location}: event_id must be a string or null")
                if correlation_id is not None and not isinstance(correlation_id, str):
                    raise ValueError(f"invalid JSONL event at {location}: correlation_id must be a string or null")
                if expected_event_id is not None and event_id != expected_event_id:
                    raise ValueError(f"invalid JSONL event at {location}: event_id does not match run/order")
                if expected_correlation is not None and correlation_id != expected_correlation:
                    raise ValueError(f"invalid JSONL event at {location}: correlation_id does not match request")
                if strict_metadata and event_id is None:
                    raise ValueError(f"strict trace event at {location} is missing event_id")
                if event_id is not None:
                    if event_id in seen_event_ids:
                        raise ValueError(f"duplicate cross-process event_id {event_id}")
                    seen_event_ids.add(event_id)

                safe_payload = event.get("safe")
                if safe_payload is None:
                    safe_payload = {}
                elif not isinstance(safe_payload, dict):
                    raise ValueError(f"invalid JSONL event at {location}: safe must be an object or null")

                local_user_value = event.get("local_user")
                local_user = stable_pseudonym(local_user_value, "puid")
                if local_user_value is not None and local_user is None:
                    if local_user_value == "puid#unavailable":
                        unavailable_pseudonym_count += 1
                    elif strict_metadata:
                        raise ValueError(f"strict trace event at {location} contains a non-stable local_user")
                identifiers = {}
                for field, prefix in SAFE_IDENTIFIER_FIELDS.items():
                    raw_identifier = safe_payload.get(field)
                    if raw_identifier is None:
                        continue
                    identifier = stable_pseudonym(raw_identifier, prefix)
                    if identifier is not None:
                        identifiers[field] = identifier
                    elif raw_identifier in {"puid#unavailable", "lobby#unavailable"}:
                        unavailable_pseudonym_count += 1
                    elif strict_metadata:
                        raise ValueError(
                            f"strict trace event at {location} contains a non-stable {field}")
                if instance_id is not None:
                    observed_pseudonyms = pseudonyms_by_instance.setdefault(instance_id, set())
                    if local_user is not None:
                        observed_pseudonyms.add(local_user)
                    observed_pseudonyms.update(identifiers.values())

                timeline_event = {
                    "time_us": time_us,
                    "instance_id": instance_id,
                    "event_id": event_id,
                    "correlation_id": correlation_id,
                    "order": order,
                    "direction": direction,
                    "function": function,
                    "request_order": request_order,
                    "result": safe_int(event.get("result")),
                    "local_user": local_user,
                    "identifiers": identifiers,
                }
                merge_key = (
                    time_us is None,
                    time_us if time_us is not None else trace_index,
                    instance_id or f"trace-{trace_index}",
                    order,
                )
                if not args.compact:
                    timeline.append((merge_key, event_count, timeline_event))
                if correlation_id is not None:
                    correlation_events.setdefault(correlation_id, []).append({
                        "direction": direction,
                        "function": function,
                        "order": order,
                        "instance_id": instance_id,
                        "async_dispatch": safe_payload.get("async_dispatch") is True,
                    })

                if instance_id is not None:
                    closure = closure_by_instance.setdefault(instance_id, {
                        "platform_release_return_order": None,
                        "shutdown_return_order": None,
                        "shutdown_result": None,
                    })
                    if function == "EOS_Platform_Release" and direction == "return":
                        closure["platform_release_return_order"] = order
                    if function == "EOS_Shutdown" and direction == "return":
                        closure["shutdown_return_order"] = order
                        closure["shutdown_result"] = safe_int(event.get("result"))

                entry = apis.setdefault(function, {
                    "imported": False,
                    "observed": False,
                    "api_versions": [],
                    "results": [],
                    "directions": [],
                })
                entry["observed"] = True
                version = safe_int(event.get("ApiVersion"))
                result_code = safe_int(event.get("result"))
                if version is not None:
                    entry["api_versions"].append(version)
                if result_code is not None:
                    entry["results"].append(result_code)
                entry["directions"].append(direction)
                direction_counts = entry.setdefault("direction_counts", {})
                direction_counts[direction] = direction_counts.get(direction, 0) + 1
                attribute = safe_payload.get("attribute")
                if isinstance(attribute, dict):
                    sanitized_attribute = {
                        "function": function,
                        "ApiVersion": safe_int(attribute.get("ApiVersion")),
                        "key": attribute.get("key")[:64] if isinstance(attribute.get("key"), str) else None,
                        "value_type": safe_int(attribute.get("value_type")),
                        "value_redacted": True,
                    }
                    attributes.append(sanitized_attribute)
                comparison_op = safe_int(safe_payload.get("comparison_op"))
                if comparison_op is not None:
                    operators.append(comparison_op)
                    operator_observations.append({
                        "function": function,
                        "comparison_op": comparison_op,
                    })
                if function == "EOS_LobbySearch_SetParameter" and isinstance(attribute, dict):
                    search_parameters.append({
                        "function": function,
                        "ApiVersion": safe_int(attribute.get("ApiVersion")),
                        "key": attribute.get("key")[:64] if isinstance(attribute.get("key"), str) else None,
                        "value_type": safe_int(attribute.get("value_type")),
                        "comparison_op": comparison_op,
                        "value_redacted": True,
                    })
                for field in SAFE_SCALAR_FIELDS:
                    value = safe_payload.get(field)
                    if value is None or isinstance(value, (dict, list, str)):
                        continue
                    if not isinstance(value, (bool, int)):
                        continue
                    fact = {
                        "instance_id": instance_id,
                        "function": function,
                        "direction": direction,
                        "field": field,
                        "value": value,
                        "first_order": order,
                        "last_order": order,
                        "observation_count": 1,
                    }
                    key = json.dumps({
                        "instance_id": instance_id,
                        "function": function,
                        "direction": direction,
                        "field": field,
                        "value": value,
                    }, sort_keys=True, separators=(",", ":"))
                    existing = safe_facts.get(key)
                    if existing is None:
                        safe_facts[key] = fact
                    else:
                        existing["last_order"] = order
                        existing["observation_count"] = int(existing["observation_count"]) + 1

            if strict_metadata and file_event_count == 0:
                raise ValueError(f"strict trace {trace_path.name} is empty")
            trace_source = {
                "file": trace_path.name,
                "sha256": sha256_file(trace_path),
                "byte_count": trace_path.stat().st_size,
                "event_count": file_event_count,
                "first_time_us": min(seen_times) if seen_times else None,
                "last_time_us": max(seen_times) if seen_times else None,
            }
            trace_sources.append(trace_source)
            if file_instance_id is not None:
                trace_instances.append(file_instance_id)
                instance_order_ranges[file_instance_id] = {
                    "first_order": min(seen_orders),
                    "last_order": max(seen_orders),
                    "event_count": file_event_count,
                }
            if file_run_id is not None:
                run_ids.add(file_run_id)
            if file_identity_namespace is not None:
                identity_namespaces.add(file_identity_namespace)

        capture["input_artifacts"]["traces"] = trace_sources

        if strict_metadata:
            if len(run_ids) != 1:
                raise ValueError(
                    "paired traces do not share exactly one run_id" if paired_requested else
                    "strict trace group does not contain exactly one run_id")
            if len(identity_namespaces) != 1:
                raise ValueError(
                    "paired traces do not share exactly one identity namespace" if paired_requested else
                    "strict trace group does not contain exactly one identity namespace")
            if len(trace_instances) != len(args.trace) or len(set(trace_instances)) != len(trace_instances):
                raise ValueError(
                    "paired traces must have one distinct instance_id per trace" if paired_requested else
                    "strict trace group must have one distinct instance_id per trace")

        for entry in apis.values():
            entry["api_versions"] = sorted_unique(entry.get("api_versions", []))
            entry["results"] = sorted_unique(entry.get("results", []))
            entry["directions"] = sorted_unique(entry.get("directions", []))

        if args.imports:
            imports = json.loads(args.imports.read_text(encoding="utf-8"))
            if not isinstance(imports, dict) or not isinstance(imports.get("imports", []), list):
                raise ValueError("import inventory must contain an imports array")
            capture["import_inventory_file"] = args.imports.name
            capture["input_artifacts"]["imports"] = {
                "file": args.imports.name,
                "sha256": sha256_file(args.imports),
                "byte_count": args.imports.stat().st_size,
            }
            ordinal_names: dict[int, list[str]] = {}
            if proxy_exports:
                for exported in proxy_exports.get("exports", []):
                    ordinal = safe_int(exported.get("ordinal")) if isinstance(exported, dict) else None
                    name = exported.get("name") if isinstance(exported, dict) else None
                    if ordinal is not None and isinstance(name, str):
                        ordinal_names.setdefault(ordinal, []).append(name)
            unattributed_ordinals = 0
            for entry in apis.values():
                entry["imported"] = False
                entry["delay_imported"] = False
            for item in imports.get("imports", []):
                if not isinstance(item, dict):
                    raise ValueError("import inventory entries must be JSON objects")
                name = item.get("name")
                if name is None:
                    ordinal = safe_int(item.get("ordinal"))
                    candidates = ordinal_names.get(ordinal, []) if ordinal is not None else []
                    if len(candidates) == 1:
                        name = candidates[0]
                    else:
                        unattributed_ordinals += 1
                if isinstance(name, str) and re.fullmatch(r"EOS_[A-Za-z0-9_]+", name):
                    entry = apis.setdefault(name, {
                        "imported": False, "observed": False, "api_versions": [],
                        "results": [], "directions": [],
                    })
                    entry["imported"] = True
                    entry["delay_imported"] = bool(entry.get("delay_imported")) or bool(item.get("delayed"))
            capture["unattributed_ordinal_import_count"] = unattributed_ordinals

        async_return_count = 0
        callback_count = 0
        callback_after_return_count = 0
        callback_before_return_count = 0
        callback_without_call_count = 0
        callback_without_return_count = 0
        async_return_without_call_count = 0
        return_without_callback_count = 0
        for events in correlation_events.values():
            async_returns = [event for event in events
                             if event["direction"] == "return" and event["async_dispatch"]]
            callbacks = [event for event in events if event["direction"] == "callback"]
            calls = [event for event in events if event["direction"] == "call"]
            async_return_count += len(async_returns)
            callback_count += len(callbacks)
            if async_returns and not callbacks:
                return_without_callback_count += len(async_returns)
            for returned in async_returns:
                if not any(call["function"] == returned["function"] and
                           call["instance_id"] == returned["instance_id"]
                           for call in calls):
                    async_return_without_call_count += 1
            for callback in callbacks:
                matching_calls = [event for event in calls
                                  if event["function"] == callback["function"] and
                                  event["instance_id"] == callback["instance_id"]]
                matching_returns = [event for event in async_returns
                                    if event["function"] == callback["function"] and
                                    event["instance_id"] == callback["instance_id"]]
                if not matching_calls:
                    callback_without_call_count += 1
                    continue
                if not matching_returns:
                    callback_without_return_count += 1
                    continue
                called = min(matching_calls, key=lambda event: event["order"])
                returned = min(matching_returns, key=lambda event: event["order"])
                if called["order"] < returned["order"] < callback["order"]:
                    callback_after_return_count += 1
                else:
                    callback_before_return_count += 1

        deferral_proven = (
            callback_count > 0 and callback_after_return_count == callback_count and
            callback_before_return_count == 0 and callback_without_call_count == 0 and
            callback_without_return_count == 0 and async_return_without_call_count == 0)
        capture_group_metadata_ready = (
            len(run_ids) == 1 and len(identity_namespaces) == 1 and
            len(trace_instances) == len(args.trace) and len(set(trace_instances)) == len(trace_instances))
        paired_metadata_ready = paired_requested and capture_group_metadata_ready
        shared_pseudonyms = (
            set.intersection(*(pseudonyms_by_instance.get(instance, set())
                               for instance in trace_instances))
            if paired_metadata_ready and trace_instances else set())
        shared_puid_count = sum(value.startswith("puid#") for value in shared_pseudonyms)
        shared_lobby_count = sum(value.startswith("lobby#") for value in shared_pseudonyms)
        stable_cross_process_pseudonyms = (
            paired_metadata_ready and unavailable_pseudonym_count == 0 and
            shared_puid_count > 0 and shared_lobby_count > 0)
        authoritative_ready = (
            stable_cross_process_pseudonyms and deferral_proven)
        paired_evidence = {
            "status": "ready" if authoritative_ready else
                      "incomplete" if paired_requested else
                      "single_instance" if capture_group_metadata_ready and len(args.trace) == 1 else
                      "not_paired",
            "authoritative_pairing_ready": authoritative_ready,
            "trace_count": len(args.trace),
            "run_id": next(iter(run_ids)) if len(run_ids) == 1 else None,
            "identity_namespace": (
                next(iter(identity_namespaces)) if len(identity_namespaces) == 1 else None),
            "instance_ids": sorted(set(trace_instances)),
            "stable_cross_process_pseudonyms": stable_cross_process_pseudonyms,
            "shared_puid_count": shared_puid_count,
            "shared_lobby_count": shared_lobby_count,
            "unavailable_pseudonym_count": unavailable_pseudonym_count,
            "deterministic_merge": paired_metadata_ready,
            "merge_key": ["time_us", "instance_id", "order"],
            "merge_clock_note": (
                "UTC time provides a deterministic display merge; cross-machine clock skew does not "
                "establish causality. Per-instance order and correlation_id establish callback deferral."),
            "async_callback_deferral": {
                "async_return_count": async_return_count,
                "callback_count": callback_count,
                "callback_after_return_count": callback_after_return_count,
                "callback_before_return_count": callback_before_return_count,
                "callback_without_call_count": callback_without_call_count,
                "callback_without_return_count": callback_without_return_count,
                "async_return_without_call_count": async_return_without_call_count,
                "return_without_callback_count": return_without_callback_count,
                "proven_for_all_observed_callbacks": deferral_proven,
            },
        }
        result["paired_trace_evidence"] = paired_evidence

        capture["status"] = "observed" if event_count else "empty"
        capture["event_count"] = event_count
        capture["run_id"] = paired_evidence["run_id"]
        capture["identity_namespace"] = paired_evidence["identity_namespace"]
        capture["instance_ids"] = paired_evidence["instance_ids"]
        capture["instance_order_ranges"] = instance_order_ranges
        single_range = (
            instance_order_ranges.get(trace_instances[0])
            if len(args.trace) == 1 and trace_instances else None)
        capture["first_order"] = single_range.get("first_order") if single_range else None
        capture["last_order"] = single_range.get("last_order") if single_range else None
        capture["first_time_us"] = min(all_times) if all_times else None
        capture["last_time_us"] = max(all_times) if all_times else None
        capture["closure_by_instance"] = closure_by_instance
        capture["sdk_shutdown_observed"] = bool(trace_instances) and all(
            closure_by_instance.get(instance, {}).get("shutdown_result") == 0
            for instance in trace_instances)
        capture["cleanly_closed"] = bool(trace_instances) and all(
            isinstance(closure_by_instance.get(instance, {}).get("platform_release_return_order"), int) and
            isinstance(closure_by_instance.get(instance, {}).get("shutdown_return_order"), int) and
            closure_by_instance[instance]["platform_release_return_order"] <
            closure_by_instance[instance]["shutdown_return_order"] and
            closure_by_instance[instance].get("shutdown_result") == 0
            for instance in trace_instances)
        capture["event_sequence_embedded"] = not args.compact
        capture["event_sequence_scope"] = (
            "capture_group_only" if not args.compact else "omitted_compact")
        if not args.compact:
            timeline.sort(key=lambda item: (item[0], item[1]))
            result["event_sequence"] = [item[2] for item in timeline]
        # JSON objects are not hashable; canonical JSON gives deterministic uniqueness.
        result["observed_attributes"] = [
            json.loads(value) for value in sorted({json.dumps(item, sort_keys=True) for item in attributes})
        ]
        result["observed_operators"] = sorted_unique(operators)
        result["observed_operator_observations"] = [
            json.loads(value) for value in sorted({
                json.dumps(item, sort_keys=True) for item in operator_observations
            })
        ]
        result["observed_search_parameters"] = [
            json.loads(value) for value in sorted({
                json.dumps(item, sort_keys=True) for item in search_parameters
            })
        ]
        result["observed_safe_facts"] = sorted(
            safe_facts.values(),
            key=lambda item: (
                str(item["instance_id"]), str(item["function"]), str(item["direction"]),
                str(item["field"]),
                json.dumps(item["value"], sort_keys=True)),
        )
        apply_capture_permission_observations(
            result, args.capture_id or capture.get("run_id"), result["observed_safe_facts"])
        for entry in apis.values():
            entry["direction_counts"] = dict(sorted(entry.get("direction_counts", {}).items()))
        result["apis"] = dict(sorted(apis.items()))
        privacy = result.setdefault("privacy", {})
        privacy["user_ids"] = (
            "run/key-namespace-scoped HMAC-SHA-256 pseudonyms when pairing metadata is ready; "
            "never comparable across identity namespaces")
        privacy["lobby_ids"] = (
            "run/key-namespace-scoped HMAC-SHA-256 pseudonyms when pairing metadata is ready; "
            "never comparable across identity namespaces")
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
            "This artifact describes exactly one run/key capture group; it makes no claim about any "
            "independent capture.",
            "Local order and correlation IDs prove only within-capture ordering and callback deferral.",
            "Compact mode omits the event timeline; input trace hashes, per-API direction counts, "
            "safe facts, and correlation proof totals remain recorded.",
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
