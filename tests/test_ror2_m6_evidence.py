from __future__ import annotations

import importlib.util
import datetime as dt
import hashlib
import json
import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock


TOOL_PATH = pathlib.Path(__file__).resolve().parents[1] / "tools" / "ror2_m6_evidence.py"
SPEC = importlib.util.spec_from_file_location("ror2_m6_evidence", TOOL_PATH)
assert SPEC is not None and SPEC.loader is not None
evidence = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = evidence
SPEC.loader.exec_module(evidence)


HOST_PUID = "puid#1111111111111111"
CLIENT_PUID = "puid#2222222222222222"
NAMESPACE = "identity#aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
RUN_ID = "m6-synthetic"
TRACE_EPOCH = dt.datetime(2026, 7, 18, 0, 0, 1, tzinfo=dt.timezone.utc)
TRACE_EPOCH_US = int(TRACE_EPOCH.timestamp() * 1_000_000)


class ProxyBuilder:
    def __init__(self, instance: str, pid: int) -> None:
        self.instance = instance
        self.pid = pid
        self.order = 0
        self.events: list[dict[str, object]] = []
        self.registrations: dict[str, tuple[int, str]] = {}

    def event(self, direction: str, function: str, *, time_us: int,
              correlation: str | None = None, request_order: int | None = None,
              tick_order: int | None = None, local_user: str | None = None,
              result: object = None, safe: dict[str, object] | None = None) -> dict[str, object]:
        self.order += 1
        event_id = f"{RUN_ID}/{self.instance}:{self.order}"
        if correlation is None and direction == "call":
            correlation = event_id
        value: dict[str, object] = {
            "time_us": time_us,
            "pid": self.pid,
            "thread": 1,
            "order": self.order,
            "run_id": RUN_ID,
            "instance_id": self.instance,
            "identity_namespace": NAMESPACE,
            "pairing_ready": True,
            "event_id": event_id,
            "correlation_id": correlation,
            "direction": direction,
            "function": function,
            "ApiVersion": 1,
            "local_user": local_user,
            "tick_order": tick_order,
            "request_order": request_order,
            "result": result,
            "safe": safe or {},
        }
        self.events.append(value)
        return value

    def sync_return(self, function: str, *, time_us: int,
                    safe: dict[str, object], result: object = 0,
                    local_user: str | None = None) -> dict[str, object]:
        call = self.event("call", function, time_us=time_us,
                          local_user=local_user, safe={})
        return self.event(
            "return", function, time_us=time_us + 1,
            correlation=call["event_id"], request_order=call["order"],
            local_user=local_user, result=result, safe=safe)

    def async_success(self, function: str, *, time_us: int, local_user: str | None,
                      call_safe: dict[str, object], callback_safe: dict[str, object],
                      inline: bool = False) -> tuple[dict[str, object], dict[str, object], dict[str, object]]:
        call = self.event(
            "call", function, time_us=time_us, local_user=local_user,
            safe=call_safe)
        if inline:
            callback = self.event(
                "callback", function, time_us=time_us + 1,
                correlation=call["event_id"], request_order=call["order"],
                local_user=local_user, result=0, safe=callback_safe)
            returned = self.event(
                "return", function, time_us=time_us + 2,
                correlation=call["event_id"], request_order=call["order"],
                local_user=local_user,
                safe={"async_dispatch": True, "callback_registered": True,
                      "forwarded": True})
            return call, returned, callback
        returned = self.event(
            "return", function, time_us=time_us + 1,
            correlation=call["event_id"], request_order=call["order"],
            local_user=local_user,
            safe={"async_dispatch": True, "callback_registered": True,
                  "forwarded": True})
        tick = self.event("call", "EOS_Platform_Tick", time_us=time_us + 2)
        callback = self.event(
            "callback", function, time_us=time_us + 3,
            correlation=call["event_id"], request_order=call["order"],
            tick_order=tick["order"], local_user=local_user,
            result=0, safe=callback_safe)
        self.event(
            "return", "EOS_Platform_Tick", time_us=time_us + 4,
            correlation=tick["event_id"], request_order=tick["order"],
            tick_order=tick["order"], safe={"forwarded": True})
        return call, returned, callback

    def register(self, function: str, *, time_us: int, notification_id: int) -> None:
        call = self.event("call", function, time_us=time_us)
        self.event(
            "return", function, time_us=time_us + 1,
            correlation=call["event_id"], request_order=call["order"],
            safe={"notification_id": notification_id})
        self.registrations[function] = (int(call["order"]), str(call["event_id"]))

    def notification(self, function: str, *, time_us: int,
                     safe: dict[str, object]) -> dict[str, object]:
        request_order, correlation = self.registrations[function]
        tick = self.event("call", "EOS_Platform_Tick", time_us=time_us)
        notification = self.event(
            "notification", function, time_us=time_us + 1,
            correlation=correlation, request_order=request_order,
            tick_order=tick["order"], safe=safe)
        self.event(
            "return", "EOS_Platform_Tick", time_us=time_us + 2,
            correlation=tick["event_id"], request_order=tick["order"],
            tick_order=tick["order"], safe={"forwarded": True})
        return notification

    def close(self, *, time_us: int) -> None:
        release = self.event("call", "EOS_Platform_Release", time_us=time_us)
        self.event(
            "return", "EOS_Platform_Release", time_us=time_us + 1,
            correlation=release["event_id"], request_order=release["order"])
        shutdown = self.event("call", "EOS_Shutdown", time_us=time_us + 2)
        self.event(
            "return", "EOS_Shutdown", time_us=time_us + 3,
            correlation=shutdown["event_id"], request_order=shutdown["order"],
            result=0)


def lobby(index: int) -> str:
    return f"lobby#{index:016x}"


def details(role: str, index: int, suffix: int) -> str:
    seed = (1 if role == "host" else 2) * 10_000 + index * 10 + suffix
    return f"details#{seed:016x}"


def search(index: int) -> str:
    return f"search#{index:016x}"


def safe_attribute(index: int) -> dict[str, object]:
    return {
        "key": "build_id", "value_type": 0, "value_redacted": True,
        "value_hmac": f"attr#{index:032x}",
    }


def write_jsonl(path: pathlib.Path, events: list[dict[str, object]]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(
        "".join(json.dumps(event, sort_keys=True) + "\n" for event in events),
        encoding="utf-8")


def read_jsonl(path: pathlib.Path) -> list[dict[str, object]]:
    return [json.loads(line) for line in path.read_text(encoding="utf-8").splitlines()]


def renumber_proxy_events(events: list[dict[str, object]]) -> None:
    old_orders = [int(event["order"]) for event in events]
    order_map = {old: new for new, old in enumerate(old_orders, 1)}
    event_id_map = {
        str(event["event_id"]):
            f"{event['run_id']}/{event['instance_id']}:{order_map[int(event['order'])]}"
        for event in events
    }
    for new_order, event in enumerate(events, 1):
        old_correlation = event.get("correlation_id")
        old_request = event.get("request_order")
        old_tick = event.get("tick_order")
        event["order"] = new_order
        event["event_id"] = f"{event['run_id']}/{event['instance_id']}:{new_order}"
        if isinstance(old_correlation, str):
            event["correlation_id"] = event_id_map.get(old_correlation, old_correlation)
        if isinstance(old_request, int) and not isinstance(old_request, bool):
            event["request_order"] = order_map[old_request]
        if isinstance(old_tick, int) and not isinstance(old_tick, bool):
            event["tick_order"] = order_map[old_tick]


def splice_proxy_events(events: list[dict[str, object]], index: int,
                        injected: list[dict[str, object]]) -> None:
    """Insert a separately built correlated stream and renumber the result."""
    offset = 1_000_000 + len(events) * 10
    order_map = {
        int(event["order"]): offset + int(event["order"])
        for event in injected
    }
    event_id_map = {
        str(event["event_id"]):
            f"{event['run_id']}/{event['instance_id']}:{order_map[int(event['order'])]}"
        for event in injected
    }
    for event in injected:
        old_order = int(event["order"])
        old_correlation = event.get("correlation_id")
        old_request = event.get("request_order")
        old_tick = event.get("tick_order")
        event["order"] = order_map[old_order]
        event["event_id"] = event_id_map[str(event["event_id"])]
        if isinstance(old_correlation, str):
            event["correlation_id"] = event_id_map.get(old_correlation, old_correlation)
        if isinstance(old_request, int) and not isinstance(old_request, bool):
            event["request_order"] = order_map[old_request]
        if isinstance(old_tick, int) and not isinstance(old_tick, bool):
            event["tick_order"] = order_map[old_tick]
    events[index:index] = injected
    renumber_proxy_events(events)


def lifecycle_events(instance: str, pid: int,
                     owner_leave_count: int = 0) -> list[dict[str, object]]:
    events: list[dict[str, object]] = [
        {"v": 1, "seq": 0, "t": 1, "pid": pid, "inst": instance,
         "tid": "t#0", "kind": "meta", "event": "run_start"},
        {"v": 1, "seq": 1, "t": 2, "pid": pid, "inst": instance,
         "tid": "t#0", "kind": "callback", "fn": "EOS_Connect_Login",
         "result": {"code": 0, "name": "EOS_Success"},
         "payload": {"puid": "puid#0"}},
    ]
    seq = 2
    for index in range(1, owner_leave_count + 1):
        corr = f"c#{index}"
        envelope = {"v": 1, "pid": pid, "inst": instance, "tid": "t#0"}
        events.extend([
            {**envelope, "seq": seq, "t": seq + 1, "kind": "call",
             "fn": "EOS_Lobby_LeaveLobby", "api": 1, "corr": corr, "args": {}},
            {**envelope, "seq": seq + 1, "t": seq + 2, "kind": "net",
             "event": "lobby_terminal", "corr": corr,
             "lobby": f"lobby#{index}", "reason": "sole_owner_leave"},
            {**envelope, "seq": seq + 2, "t": seq + 3, "kind": "return",
             "fn": "EOS_Lobby_LeaveLobby", "corr": corr, "void": True},
            {**envelope, "seq": seq + 3, "t": seq + 4, "kind": "callback",
             "fn": "EOS_Lobby_LeaveLobby", "corr": corr,
             "result": {"code": 0, "name": "EOS_Success"}, "payload": {}},
        ])
        seq += 4
    events.append(
        {"v": 1, "seq": seq, "t": seq + 1, "pid": pid, "inst": instance,
         "tid": "t#0", "kind": "meta", "event": "shutdown"})
    return events


def write_resource(path: pathlib.Path, *, exceed: bool = False,
                   uaf_status: str = "passed") -> None:
    detector = path.with_name("uaf-detector.log")
    detector.write_bytes(b"synthetic full-process detector: no findings\n")
    detector_sha = hashlib.sha256(detector.read_bytes()).hexdigest().upper()
    roles: dict[str, object] = {}
    for role, pid in (("host", 1001), ("client", 1002)):
        samples = []
        for cycle in range(11):
            private = 100_000_000 + cycle * 1000
            if exceed and role == "host" and cycle == 10:
                private += 20_000_000
            observed = (
                TRACE_EPOCH - dt.timedelta(seconds=1) if cycle == 0 else
                TRACE_EPOCH + dt.timedelta(seconds=cycle * 10 + 1))
            samples.append({
                "cycle": cycle,
                "phase": "baseline" if cycle == 0 else f"after-cycle-{cycle}",
                "time_utc": observed.isoformat().replace("+00:00", "Z"),
                "private_bytes": private,
                "working_set_bytes": 80_000_000 + cycle * 1000,
                "handle_count": 200 + cycle,
            })
        roles[role] = {
            "pid": pid,
            "process_identity": {
                "creation_time_100ns": 13_000_000_000_000_000 + pid,
                "image_path": r"C:\Games\Risk of Rain 2.exe",
            },
            "termination": {"observed": True, "exit_code": 0, "forced": False},
            "samples": samples,
        }
    path.write_text(json.dumps({
        "artifact_kind": "ror2_m6_resource_evidence",
        "schema_version": 1,
        "run_id": RUN_ID,
        "roles": roles,
        "bounds": {
            "max_private_bytes_growth": 1_000_000,
            "max_working_set_bytes_growth": 1_000_000,
            "max_handle_count_growth": 20,
        },
        "deadlock_watchdog": {
            "status": "passed", "scope": "ten_cycle_sequence",
            "timeout_seconds": 30,
            "observed_exit_codes": {"host": 0, "client": 0},
        },
        "use_after_free_detector": {
            "status": uaf_status, "detector": "synthetic full-process verifier",
            "scope": "both_ror2_processes_full_capture",
            "evidence_file": detector.name,
            "evidence_sha256": detector_sha,
            "detector_exit_code": 0,
        },
    }, indent=2), encoding="utf-8")


def write_failed_wait_resource(path: pathlib.Path) -> None:
    write_resource(path)
    document = json.loads(path.read_text(encoding="utf-8"))
    for role in ("host", "client"):
        document["roles"][role]["termination"] = {
            "observed": False, "exit_code": None, "forced": None,
        }
        document["roles"][role]["process_identity"]["image_path"] = (
            r"C:\Games\Risk of Rain 2\Risk of Rain 2.exe")
    document["deadlock_watchdog"] = {
        "status": "failed", "scope": "ten_cycle_sequence",
        "timeout_seconds": 180.0,
        "observed_exit_codes": {"host": None, "client": None},
    }
    anchor = dt.datetime.fromisoformat(
        document["roles"]["host"]["samples"][10]["time_utc"].replace("Z", "+00:00"))
    document["updated_utc"] = (
        anchor + dt.timedelta(seconds=180)).isoformat().replace("+00:00", "Z")
    path.write_text(json.dumps(document, indent=2), encoding="utf-8")


def set_release_marker_elapsed(
        root: pathlib.Path, resource_path: pathlib.Path,
        host_elapsed_ms: int = 423_000, client_elapsed_ms: int = 423_002) -> None:
    resource = json.loads(resource_path.read_text(encoding="utf-8"))
    anchor = dt.datetime.fromisoformat(
        resource["roles"]["host"]["samples"][10]["time_utc"].replace("Z", "+00:00"))
    anchor_ms = int(anchor.timestamp() * 1000)
    for role, elapsed in (("host", host_elapsed_ms), ("client", client_elapsed_ms)):
        marker_path = root / role / "detector" / "process-exit.ini"
        values: dict[str, object] = {}
        for line in marker_path.read_text(encoding="utf-8").splitlines():
            key, value = line.split("=", 1)
            values[key] = value
        values["utc_unix_ms"] = anchor_ms + elapsed
        write_ini(marker_path, values)
    refresh_release_final_manifest(root)


def write_exit_reconciliation_fixture(
        path: pathlib.Path, root: pathlib.Path, resource_path: pathlib.Path
        ) -> pathlib.Path:
    resource = json.loads(resource_path.read_text(encoding="utf-8"))
    watchdog = resource["deadlock_watchdog"]
    roles: dict[str, object] = {}
    for role in ("host", "client"):
        marker = root / role / "detector" / "process-exit.ini"
        roles[role] = {
            "pid": resource["roles"][role]["pid"],
            "process_identity": resource["roles"][role]["process_identity"],
            "process_exit_marker": {
                "file": str(marker),
                "sha256": hashlib.sha256(marker.read_bytes()).hexdigest().upper(),
            },
        }
    final_manifest = root / "audit" / "final-manifest.json"
    launch_manifest = root / "launch" / "launch-manifest.ini"
    controller_state = root / "m6-controller-state.json"
    path.write_text(json.dumps({
        "artifact_kind": "ror2_m6_exit_reconciliation_evidence",
        "schema_version": 1,
        "contract": "ror2_m6_launcher_retained_exit_reconciliation_v1",
        "run_id": resource["run_id"],
        "artifact_root": str(root),
        "original_resource_evidence": {
            "file": str(resource_path),
            "sha256": hashlib.sha256(resource_path.read_bytes()).hexdigest().upper(),
        },
        "finalized_capture": {
            "controller_state": {
                "file": str(controller_state),
                "sha256": hashlib.sha256(controller_state.read_bytes()).hexdigest().upper(),
            },
            "final_manifest": {
                "file": str(final_manifest),
                "sha256": hashlib.sha256(final_manifest.read_bytes()).hexdigest().upper(),
            },
            "launch_manifest": {
                "file": str(launch_manifest),
                "sha256": hashlib.sha256(launch_manifest.read_bytes()).hexdigest().upper(),
            },
            "roles": roles,
        },
        "original_failed_wait": {
            "status": watchdog["status"], "scope": watchdog["scope"],
            "timeout_seconds": watchdog["timeout_seconds"],
            "observed_exit_codes": watchdog["observed_exit_codes"],
            "terminations": {
                role: resource["roles"][role]["termination"]
                for role in ("host", "client")
            },
            "resource_updated_utc": resource["updated_utc"],
        },
        "operator_attestation": {
            "normal_ui_exit_observed": True, "forced_or_killed": False,
        },
        "bounded_exit": {
            "anchor": "paired_after_cycle_10_sample",
            "anchor_time_utc": resource["roles"]["host"]["samples"][10]["time_utc"],
            "selected_cycles": list(range(1, 11)),
            "maximum_seconds": 3600,
        },
    }, indent=2), encoding="utf-8")
    return path


def create_capture(root: pathlib.Path, *, cycle_count: int = 10,
                   omit_client_roster_cycle: int | None = None,
                   inline_create_cycle: int | None = None,
                   owner_leave_terminal: bool = False,
                   owner_leave_signal: bool = False,
                   inline_update_after_cycles: bool = False,
                   create_friends_then_public: bool = False,
                   call_only_helper: bool = False) -> pathlib.Path:
    host = ProxyBuilder("host-role", 1001)
    client = ProxyBuilder("client-role", 1002)
    host.event("call", "EOS_Initialize", time_us=TRACE_EPOCH_US - 20, safe={})
    client.event("call", "EOS_Initialize", time_us=TRACE_EPOCH_US - 20, safe={})
    notify = "EOS_Lobby_AddNotifyLobbyUpdateReceived"
    host.register(notify, time_us=10, notification_id=1)
    client.register(notify, time_us=10, notification_id=1)

    for index in range(1, cycle_count + 1):
        base = TRACE_EPOCH_US + index * 10_000_000
        lobby_id = lobby(index)
        host_handle = details("host", index, 1)
        client_handle = details("client", index, 1)
        search_handle = search(index)

        host.async_success(
            "EOS_Lobby_CreateLobby", time_us=base,
            local_user=HOST_PUID,
            call_safe={"max_members": 4,
                       "permission": 1 if create_friends_then_public else 0,
                       "presence": True, "allow_invites": True},
            callback_safe={"lobby_id": lobby_id},
            inline=(inline_create_cycle == index))
        if create_friends_then_public:
            host.async_success(
                "EOS_Lobby_UpdateLobby", time_us=base + 5,
                local_user=None, call_safe={},
                callback_safe={"lobby_id": lobby_id})
        host.sync_return(
            "EOS_Lobby_CopyLobbyDetailsHandle", time_us=base + 8,
            local_user=HOST_PUID,
            safe={"details_handle": host_handle, "lobby_id": lobby_id})
        host.sync_return(
            "EOS_LobbyDetails_CopyInfo", time_us=base + 10,
            safe={"details_handle": host_handle, "lobby_id": lobby_id,
                  "owner_user": HOST_PUID, "permission": 0,
                  "available_slots": 3, "max_members": 4,
                  "allow_invites": True})
        host.sync_return(
            "EOS_LobbyDetails_GetAttributeCount", time_us=base + 11,
            safe={"details_handle": host_handle, "lobby_id": lobby_id,
                  "count": 1}, result=None)
        host.sync_return(
            "EOS_LobbyDetails_CopyAttributeByIndex", time_us=base + 13,
            safe={"details_handle": host_handle, "lobby_id": lobby_id,
                  "index": 0, "attribute": safe_attribute(index),
                  "visibility": 0})
        host.sync_return(
            "EOS_LobbyDetails_CopyAttributeByKey", time_us=base + 15,
            safe={"details_handle": host_handle, "lobby_id": lobby_id,
                  "attribute": safe_attribute(index), "visibility": 0})

        client.async_success(
            "EOS_LobbySearch_Find", time_us=base + 20,
            local_user=CLIENT_PUID,
            call_safe={"search_handle": search_handle}, callback_safe={})
        client.sync_return(
            "EOS_LobbySearch_GetSearchResultCount", time_us=base + 26,
            safe={"search_handle": search_handle, "count": 1}, result=None)
        client.sync_return(
            "EOS_LobbySearch_CopySearchResultByIndex", time_us=base + 28,
            safe={"search_handle": search_handle, "search_index": 0,
                  "details_handle": client_handle, "lobby_id": lobby_id})
        client.sync_return(
            "EOS_LobbyDetails_CopyInfo", time_us=base + 30,
            safe={"search_handle": search_handle, "search_index": 0,
                  "details_handle": client_handle, "lobby_id": lobby_id,
                  "owner_user": HOST_PUID, "permission": 0,
                  "available_slots": 3, "max_members": 4,
                  "allow_invites": True})
        client.sync_return(
            "EOS_LobbyDetails_GetAttributeCount", time_us=base + 31,
            safe={"search_handle": search_handle, "search_index": 0,
                  "details_handle": client_handle, "lobby_id": lobby_id,
                  "count": 1}, result=None)
        client.sync_return(
            "EOS_LobbyDetails_CopyAttributeByIndex", time_us=base + 33,
            safe={"search_handle": search_handle, "search_index": 0,
                  "details_handle": client_handle, "lobby_id": lobby_id,
                  "index": 0, "attribute": safe_attribute(index),
                  "visibility": 0})
        client.sync_return(
            "EOS_LobbyDetails_CopyAttributeByKey", time_us=base + 35,
            safe={"search_handle": search_handle, "search_index": 0,
                  "details_handle": client_handle, "lobby_id": lobby_id,
                  "attribute": safe_attribute(index), "visibility": 0})
        client.async_success(
            "EOS_Lobby_JoinLobby", time_us=base + 40,
            local_user=CLIENT_PUID,
            call_safe={"details_handle": client_handle, "lobby_id": lobby_id,
                       "presence": True},
            callback_safe={"lobby_id": lobby_id})
        host.notification(notify, time_us=base + 50,
                          safe={"lobby_id": lobby_id})
        client.notification(notify, time_us=base + 52,
                            safe={"lobby_id": lobby_id})

        host.sync_return(
            "EOS_LobbyDetails_GetMemberCount", time_us=base + 55,
            safe={"details_handle": host_handle, "lobby_id": lobby_id, "count": 2},
            result=None)
        for member_index, member in enumerate((HOST_PUID, CLIENT_PUID)):
            host.sync_return(
                "EOS_LobbyDetails_GetMemberByIndex", time_us=base + 56 + member_index * 2,
                safe={"details_handle": host_handle, "lobby_id": lobby_id,
                      "index": member_index, "member_user": member}, result=None)

        client.sync_return(
            "EOS_LobbyDetails_GetMemberCount", time_us=base + 55,
            safe={"details_handle": client_handle, "lobby_id": lobby_id, "count": 2},
            result=None)
        client_members = ((HOST_PUID, CLIENT_PUID)
                          if omit_client_roster_cycle != index else (HOST_PUID,))
        for member_index, member in enumerate(client_members):
            client.sync_return(
                "EOS_LobbyDetails_GetMemberByIndex", time_us=base + 56 + member_index * 2,
                safe={"details_handle": client_handle, "lobby_id": lobby_id,
                      "index": member_index, "member_user": member}, result=None)

        client.async_success(
            "EOS_Lobby_LeaveLobby", time_us=base + 65,
            local_user=CLIENT_PUID, call_safe={"lobby_id": lobby_id},
            callback_safe={"lobby_id": lobby_id})
        host.notification(notify, time_us=base + 72,
                          safe={"lobby_id": lobby_id})
        host.sync_return(
            "EOS_LobbyDetails_GetMemberCount", time_us=base + 75,
            safe={"details_handle": host_handle, "lobby_id": lobby_id, "count": 1},
            result=None)
        host.sync_return(
            "EOS_LobbyDetails_GetMemberByIndex", time_us=base + 77,
            safe={"details_handle": host_handle, "lobby_id": lobby_id,
                  "index": 0, "member_user": HOST_PUID}, result=None)
        host.async_success(
            ("EOS_Lobby_LeaveLobby" if owner_leave_terminal
             else "EOS_Lobby_DestroyLobby"), time_us=base + 82,
            local_user=HOST_PUID, call_safe={"lobby_id": lobby_id},
            callback_safe={"lobby_id": lobby_id})

    if inline_update_after_cycles:
        host.async_success(
            "EOS_Lobby_UpdateLobby",
            time_us=TRACE_EPOCH_US + (cycle_count + 1) * 10_000_000 - 20,
            local_user=None, call_safe={}, callback_safe={"lobby_id": lobby(1)},
            inline=True)
    if call_only_helper:
        host.event(
            "call", "EOS_ProductUserId_FromString",
            time_us=TRACE_EPOCH_US + (cycle_count + 1) * 10_000_000 - 10,
            safe={"redacted": True})
    host.close(time_us=TRACE_EPOCH_US + (cycle_count + 1) * 10_000_000)
    client.close(time_us=TRACE_EPOCH_US + (cycle_count + 1) * 10_000_000)
    write_jsonl(root / "host" / "logs" / "proxy.jsonl", host.events)
    write_jsonl(root / "client" / "logs" / "proxy.jsonl", client.events)
    write_jsonl(root / "host" / "run" / "trace.jsonl",
                lifecycle_events(
                    "host-role", 1001,
                    cycle_count if owner_leave_terminal and owner_leave_signal else 0))
    write_jsonl(root / "client" / "run" / "trace.jsonl",
                lifecycle_events("client-role", 1002))
    prepare_options = {
        "run_label": RUN_ID,
        "host_instance": "host-role",
        "client_instance": "client-role",
    }
    artifact_map = {
        "capture_plan": str(root / "capture-plan.json"),
        "launch_manifest": str(root / "launch" / "launch-manifest.ini"),
        "host_proxy_log": str(root / "host" / "logs" / "proxy.jsonl"),
        "client_proxy_log": str(root / "client" / "logs" / "proxy.jsonl"),
        "host_unity_log": str(root / "host" / "logs" / "unity.log"),
        "client_unity_log": str(root / "client" / "logs" / "unity.log"),
    }
    plan = {
        "artifact_kind": "ror2_m6_capture_plan",
        "schema_version": 1,
        "mode": "emulator_proxy_dual_direct",
        "prepare_options": prepare_options,
        "expected_sha256": evidence.LEGACY_CONTROLLER_SHA256,
        "artifact_paths": artifact_map,
        "launcher_contract": {
            "proxy_trace_scope": "complete_api_stream_with_tick_order",
            "proxy_record_append": "immediate_complete_writefile",
            "emulator_trace_level": "lifecycle",
            "crossplay_backend": "EOS",
            "crossplay_forced": True,
            "exact_crossplay_argument": "--enableCrossplay",
            "secondary_monitor": 2,
            "secondary_monitor_enforced_by_launcher_mode": True,
            "monitor_argument": "-monitor 2",
            "distinct_role_paths_and_labels": True,
            "fresh_output_files_required": True,
            "shared_proxy_run_label": RUN_ID,
        },
    }
    plan_path = root / "capture-plan.json"
    plan_path.write_text(json.dumps(plan, indent=2), encoding="utf-8")
    runtime_os = {"name": "windows", "version": "10.0.19045", "wine": None}
    for role, instance in (("host", "host-role"), ("client", "client-role")):
        (root / role / "run" / "runtime.json").write_text(json.dumps({
            "schema_version": 1,
            "instance_label": instance,
            "os": runtime_os,
            "config": {"trace_level": "lifecycle"},
        }, indent=2), encoding="utf-8")
    (root / "launch").mkdir()
    (root / "launch" / "launch-manifest.ini").write_text(
        "status=launched\n"
        "mode=emulator_proxy_dual_direct\n"
        "utc_unix_ms=1784332800000\n"
        "host_pid=1001\n"
        "client_pid=1002\n",
        encoding="utf-8")
    (root / "host" / "logs" / "unity.log").write_text("normal\n", encoding="utf-8")
    (root / "client" / "logs" / "unity.log").write_text("normal\n", encoding="utf-8")
    state = {
        "artifact_kind": "ror2_m6_controller_state",
        "schema_version": 1,
        "status": "deployed",
        "artifact_root": str(root),
        "artifact_paths": artifact_map,
        "expected_sha256": evidence.LEGACY_CONTROLLER_SHA256,
        "prepare_options": prepare_options,
        "bindings": {
            "capture_plan": hashlib.sha256(plan_path.read_bytes()).hexdigest().upper(),
            "launcher": evidence.LEGACY_CONTROLLER_SHA256["launcher"],
        },
    }
    state["integrity_sha256"] = hashlib.sha256(json.dumps(
        state, sort_keys=True, separators=(",", ":"), ensure_ascii=False
    ).encode("utf-8")).hexdigest().upper()
    (root / "m6-controller-state.json").write_text(
        json.dumps(state, indent=2), encoding="utf-8")
    return root


def _rewrite_state_integrity(root: pathlib.Path, **changes: object) -> None:
    state_path = root / "m6-controller-state.json"
    state = json.loads(state_path.read_text(encoding="utf-8"))
    state.pop("integrity_sha256", None)
    state.update(changes)
    state["integrity_sha256"] = hashlib.sha256(json.dumps(
        state, sort_keys=True, separators=(",", ":"), ensure_ascii=False
    ).encode("utf-8")).hexdigest().upper()
    state_path.write_text(json.dumps(state, indent=2), encoding="utf-8")


def finalize_capture(root: pathlib.Path) -> pathlib.Path:
    relative_paths = [
        "host/logs/proxy.jsonl",
        "client/logs/proxy.jsonl",
        "host/run/trace.jsonl",
        "client/run/trace.jsonl",
        "capture-plan.json",
        "host/run/runtime.json",
        "client/run/runtime.json",
        "launch/launch-manifest.ini",
        "host/logs/unity.log",
        "client/logs/unity.log",
    ]
    for role in ("host", "client"):
        relative_paths.extend(
            f"{role}/run/{path.name}"
            for path in sorted((root / role / "run").glob("trace.*.jsonl")))
    artifacts = []
    for relative in relative_paths:
        content = (root / relative).read_bytes()
        artifacts.append({
            "relative_path": relative,
            "byte_count": len(content),
            "sha256": hashlib.sha256(content).hexdigest().upper(),
        })
    capture_plan = (root / "capture-plan.json").read_bytes()
    manifest = {
        "artifact_kind": "ror2_m6_final_manifest",
        "schema_version": 1,
        "artifact_root": str(root),
        "expected_sha256": evidence.LEGACY_CONTROLLER_SHA256,
        "capture_plan_sha256": hashlib.sha256(capture_plan).hexdigest().upper(),
        "missing_expected_artifacts": [],
        "artifacts": artifacts,
    }
    manifest_path = root / "audit" / "final-manifest.json"
    manifest_path.parent.mkdir(exist_ok=True)
    manifest_path.write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    manifest_sha = hashlib.sha256(manifest_path.read_bytes()).hexdigest().upper()
    _rewrite_state_integrity(
        root, status="finalized", final_manifest_sha256=manifest_sha)
    return manifest_path


def native_asan_options(prefix: pathlib.Path) -> str:
    return (
        "abort_on_error=1:allocator_may_return_null=0:detect_leaks=0:exitcode=86:"
        f'halt_on_error=1:log_path="{prefix}":print_summary=1:verbosity=1')


def write_ini(path: pathlib.Path, values: dict[str, object]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(
        "".join(f"{key}={value}\n" for key, value in values.items()), encoding="utf-8")


def native_manifest_contract(root: pathlib.Path, game_dir: pathlib.Path) -> dict[str, object]:
    runtime = (game_dir / "Risk of Rain 2_Data" / "Plugins" / "x86_64" /
               "clang_rt.asan_dynamic-x86_64.dll")
    baseline = {"present": False, "sha256": None, "byte_count": 0}
    return {
        "claim_scope": (
            "Detector provenance and files only; ASan initialization, findings, clean "
            "termination, and UAF status require semantic validation."),
        "instrumented_emulator_sha256": evidence.EXPECTED_CONTROLLER_SHA256["emulator"],
        "runtime": {
            "basename": "clang_rt.asan_dynamic-x86_64.dll",
            "deployed_path": str(runtime),
            "sha256": evidence.EXPECTED_CONTROLLER_SHA256["asan_runtime"],
            "preexisting_baseline": baseline,
            "baseline_recovery_path": None,
        },
        "launcher_attestation": {
            "detector_contract": "asan_dynamic_native_log_v1",
            "launch_manifest_schema_version": 2,
            "process_exit_marker_schema_version": 2,
            "runtime_path_and_both_process_module_loads_before_manifest": True,
            "required_loaded_flag": "1",
            "process_exit_monitor": "launcher_retained_process_handles",
            "process_exit_observed_flag": "1",
            "process_handle_retained_until_exit_flag": "1",
            "required_native_log_initialization_marker_count": 1,
            "required_native_log_finding_marker_count": 0,
        },
        "roles": {
            role: {
                "log_prefix": str(root / role / "detector" / "asan"),
                "options": native_asan_options(root / role / "detector" / "asan"),
                "native_log_name": "asan.<launcher_pid>",
                "native_log_max_bytes": 64 * 1024 * 1024,
                "exit_marker": str(root / role / "detector" / "process-exit.ini"),
            }
            for role in ("host", "client")
        },
    }


def refresh_native_final_manifest(root: pathlib.Path) -> None:
    manifest_path = root / "audit" / "final-manifest.json"
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    expected_relatives = [
        "launch/ror2_instance_launcher.exe",
        "host/logs/proxy.jsonl", "client/logs/proxy.jsonl",
        "host/run/trace.jsonl", "client/run/trace.jsonl",
        "host/run/runtime.json", "client/run/runtime.json",
        "capture-plan.json", "launch/launch-manifest.ini",
        "host/logs/unity.log", "client/logs/unity.log",
        "host/detector/process-exit.ini", "client/detector/process-exit.ini",
        "host/detector/asan.1001", "client/detector/asan.1002",
    ]
    artifacts = []
    missing = []
    for relative in expected_relatives:
        path = root / relative
        if not path.is_file():
            missing.append(relative)
            continue
        content = path.read_bytes()
        artifacts.append({
            "relative_path": relative,
            "byte_count": len(content),
            "sha256": hashlib.sha256(content).hexdigest().upper(),
        })
    manifest["artifacts"] = artifacts
    manifest["missing_expected_artifacts"] = missing
    manifest["capture_plan_sha256"] = hashlib.sha256(
        (root / "capture-plan.json").read_bytes()).hexdigest().upper()
    manifest_path.write_text(json.dumps(manifest, indent=2), encoding="utf-8")

    state_path = root / "m6-controller-state.json"
    state = json.loads(state_path.read_text(encoding="utf-8"))
    state.pop("integrity_sha256", None)
    state["bindings"]["capture_plan"] = manifest["capture_plan_sha256"]
    state["final_manifest_sha256"] = hashlib.sha256(
        manifest_path.read_bytes()).hexdigest().upper()
    state["integrity_sha256"] = hashlib.sha256(json.dumps(
        state, sort_keys=True, separators=(",", ":"), ensure_ascii=False
    ).encode("utf-8")).hexdigest().upper()
    state_path.write_text(json.dumps(state, indent=2), encoding="utf-8")


def upgrade_capture_to_native_asan_v2(root: pathlib.Path, launcher_bytes: bytes) -> None:
    game_dir = pathlib.Path(r"C:\Games\Risk of Rain 2")
    game_exe = game_dir / "Risk of Rain 2.exe"
    runtime = (game_dir / "Risk of Rain 2_Data" / "Plugins" / "x86_64" /
               "clang_rt.asan_dynamic-x86_64.dll")
    baseline = {"present": False, "sha256": None, "byte_count": 0}
    launcher_path = root / "launch" / "ror2_instance_launcher.exe"
    launcher_path.write_bytes(launcher_bytes)

    for role, pid in (("host", 1001), ("client", 1002)):
        detector_dir = root / role / "detector"
        detector_dir.mkdir(parents=True)
        prefix = detector_dir / "asan"
        native_log = detector_dir / f"asan.{pid}"
        log_bytes = (
            f"=={pid}==AddressSanitizer: failed to intercept 'ucrtbase!_recalloc_base'\n"
            f"=={pid}==AddressSanitizer Init done\n").encode("ascii")
        native_log.write_bytes(log_bytes)
        write_ini(detector_dir / "process-exit.ini", {
            "schema_version": 2,
            "status": "clean_exit",
            "role": role,
            "pid": pid,
            "exit_code": 0,
            "utc_unix_ms": 1784332801000 + pid,
            "detector_contract": "asan_dynamic_native_log_v1",
            "process_exit_observed": 1,
            "process_handle_retained_until_exit": 1,
            "asan_runtime_path": runtime,
            "asan_log_prefix": prefix,
            "asan_log_file": f"asan.{pid}",
            "asan_log_path": native_log,
            "asan_log_size_bytes": len(log_bytes),
            "asan_init_marker_count": 1,
            "asan_finding_marker_count": 0,
            "asan_options": native_asan_options(prefix),
        })

    plan_path = root / "capture-plan.json"
    plan = json.loads(plan_path.read_text(encoding="utf-8"))
    plan["schema_version"] = 2
    plan["execution_profile"] = evidence.ASAN_EXECUTION_PROFILE
    plan["prepare_options"]["execution_profile"] = evidence.ASAN_EXECUTION_PROFILE
    plan["expected_sha256"] = dict(evidence.EXPECTED_CONTROLLER_SHA256)
    plan["preexisting_asan_runtime"] = baseline
    plan["game_paths"] = {"game_exe": str(game_exe), "asan_runtime": str(runtime)}
    plan["artifact_paths"].update({
        "launcher": str(launcher_path),
        "host_asan_exit_marker": str(root / "host" / "detector" / "process-exit.ini"),
        "client_asan_exit_marker": str(root / "client" / "detector" / "process-exit.ini"),
        "recovery_asan_runtime": str(root / "recovery" /
                                     "clang_rt.asan_dynamic-x86_64.preexisting.dll"),
    })
    plan["launcher_contract"]["asan_detector"] = {
        "detector_contract": "asan_dynamic_native_log_v1",
        "launch_manifest_schema_version": 2,
        "process_exit_marker_schema_version": 2,
        "instrumented_emulator_sha256": evidence.EXPECTED_CONTROLLER_SHA256["emulator"],
        "runtime_basename": "clang_rt.asan_dynamic-x86_64.dll",
        "runtime_sha256": evidence.EXPECTED_CONTROLLER_SHA256["asan_runtime"],
        "runtime_path": str(runtime),
        "runtime_loaded_verification": "exact_process_module_path_before_launched_manifest",
        "host_log_prefix": str(root / "host" / "detector" / "asan"),
        "client_log_prefix": str(root / "client" / "detector" / "asan"),
        "host_options": native_asan_options(root / "host" / "detector" / "asan"),
        "client_options": native_asan_options(root / "client" / "detector" / "asan"),
        "native_log_filename": "asan.<decimal_process_id>",
        "native_log_required_initialization_marker_count": 1,
        "native_log_required_finding_marker_count": 0,
        "native_log_max_bytes": 64 * 1024 * 1024,
        "process_exit_monitor": "launcher_retained_process_handles",
        "host_exit_marker": str(root / "host" / "detector" / "process-exit.ini"),
        "client_exit_marker": str(root / "client" / "detector" / "process-exit.ini"),
        "preexisting_runtime": baseline,
    }
    plan["launcher_contract"].update({
        "execution_profile": evidence.ASAN_EXECUTION_PROFILE,
        "launcher_binary": {
            "sha256": evidence.EXPECTED_CONTROLLER_SHA256["launcher"],
            "byte_count": evidence.EXPECTED_LAUNCHER_BYTE_COUNT,
        },
        "window_maintenance": {
            "activation": "non_activating",
            "positioning": "synchronous",
            "outer_size": "dpi_aware_for_exact_1280x720_client",
            "exact_match_fast_path": "read_only_no_window_messages",
        },
        "final_window_verification": {
            "timing": "before_launched_manifest",
            "shared_readiness_deadline_ms": 300000,
            "poll_interval_ms": 1000,
            "window_rediscovery": "both_roles_every_poll",
            "success_condition": "both_exact_contracts_in_same_poll",
            "process_exit_or_image_mismatch": "immediate_failure",
            "retained_process_handle_active": True,
            "process_image_matches_requested_executable": True,
            "current_visible_top_level_hwnd_required": True,
            "exact_client_size": {"width": 1280, "height": 720},
            "both_client_corners_inside_selected_rcWork": True,
            "MonitorFromWindow_matches_selected_HMONITOR": True,
        },
        "failed_launch_manifest": {
            "schema_version": 2,
            "field_set": [
                "schema_version", "status", "mode", "utc_unix_ms",
                "host_pid", "client_pid", "error",
            ],
            "prelaunch_pids": "both_zero",
            "post_creation_geometry_failure_pids": (
                "both_distinct_launcher_owned_uint32_process_ids"),
            "semantic_claim": "diagnostic_only",
        },
    })
    plan_path.write_text(json.dumps(plan, indent=2), encoding="utf-8")

    write_ini(root / "launch" / "launch-manifest.ini", {
        "schema_version": 2,
        "status": "launched",
        "mode": "emulator_proxy_dual_direct",
        "utc_unix_ms": 1784332800000,
        "host_pid": 1001,
        "client_pid": 1002,
        "detector_contract": "asan_dynamic_native_log_v1",
        "asan_runtime_path": runtime,
        "host_asan_runtime_loaded": 1,
        "client_asan_runtime_loaded": 1,
        "host_asan_exit_marker": root / "host" / "detector" / "process-exit.ini",
        "client_asan_exit_marker": root / "client" / "detector" / "process-exit.ini",
        "host_asan_log_prefix": root / "host" / "detector" / "asan",
        "client_asan_log_prefix": root / "client" / "detector" / "asan",
        "host_asan_options": native_asan_options(root / "host" / "detector" / "asan"),
        "client_asan_options": native_asan_options(root / "client" / "detector" / "asan"),
        "host_process_image": game_exe,
        "client_process_image": game_exe,
        "process_exit_monitor": "launcher_retained_process_handles",
    })

    state_path = root / "m6-controller-state.json"
    state = json.loads(state_path.read_text(encoding="utf-8"))
    state.pop("integrity_sha256", None)
    state["schema_version"] = 2
    state["status"] = "finalized"
    state["prepare_options"] = plan["prepare_options"]
    state["expected_sha256"] = dict(evidence.EXPECTED_CONTROLLER_SHA256)
    state["preexisting_asan_runtime"] = baseline
    state["artifact_paths"] = plan["artifact_paths"]
    state["bindings"] = {
        "capture_plan": hashlib.sha256(plan_path.read_bytes()).hexdigest().upper(),
        "launcher": hashlib.sha256(launcher_bytes).hexdigest().upper(),
    }
    state_path.write_text(json.dumps(state, indent=2), encoding="utf-8")

    manifest_path = root / "audit" / "final-manifest.json"
    manifest_path.parent.mkdir(exist_ok=True)
    manifest_path.write_text(json.dumps({
        "artifact_kind": "ror2_m6_final_manifest",
        "schema_version": 2,
        "artifact_root": str(root),
        "execution_profile": evidence.ASAN_EXECUTION_PROFILE,
        "expected_sha256": dict(evidence.EXPECTED_CONTROLLER_SHA256),
        "capture_plan_sha256": state["bindings"]["capture_plan"],
        "asan_detector_contract": native_manifest_contract(root, game_dir),
        "missing_expected_artifacts": [],
        "artifacts": [],
    }, indent=2), encoding="utf-8")
    refresh_native_final_manifest(root)


def refresh_release_final_manifest(root: pathlib.Path) -> None:
    manifest_path = root / "audit" / "final-manifest.json"
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    relative_paths = [
        "launch/ror2_instance_launcher.exe",
        "host/logs/proxy.jsonl", "client/logs/proxy.jsonl",
        "host/run/trace.jsonl", "client/run/trace.jsonl",
        "host/run/runtime.json", "client/run/runtime.json",
        "capture-plan.json", "launch/launch-manifest.ini",
        "host/logs/unity.log", "client/logs/unity.log",
        "host/detector/process-exit.ini", "client/detector/process-exit.ini",
    ]
    artifacts = []
    for relative in relative_paths:
        content = (root / relative).read_bytes()
        artifacts.append({
            "relative_path": relative, "byte_count": len(content),
            "sha256": hashlib.sha256(content).hexdigest().upper(),
        })
    manifest["artifacts"] = artifacts
    manifest["missing_expected_artifacts"] = []
    manifest["capture_plan_sha256"] = hashlib.sha256(
        (root / "capture-plan.json").read_bytes()).hexdigest().upper()
    manifest_path.write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    state_path = root / "m6-controller-state.json"
    state = json.loads(state_path.read_text(encoding="utf-8"))
    state.pop("integrity_sha256", None)
    state["bindings"]["capture_plan"] = manifest["capture_plan_sha256"]
    state["final_manifest_sha256"] = hashlib.sha256(
        manifest_path.read_bytes()).hexdigest().upper()
    state["integrity_sha256"] = hashlib.sha256(json.dumps(
        state, sort_keys=True, separators=(",", ":"), ensure_ascii=False
    ).encode("utf-8")).hexdigest().upper()
    state_path.write_text(json.dumps(state, indent=2), encoding="utf-8")


def upgrade_capture_to_release_v3(root: pathlib.Path, launcher_bytes: bytes) -> None:
    game_dir = pathlib.Path(r"C:\Games\Risk of Rain 2")
    game_exe = game_dir / "Risk of Rain 2.exe"
    renamed_emulator = (game_dir / "Risk of Rain 2_Data" / "Plugins" / "x86_64" /
                        "EOSSDKOriginal.dll")
    baseline = {"present": False, "sha256": None, "byte_count": 0}
    launcher_path = root / "launch" / "ror2_instance_launcher.exe"
    launcher_path.write_bytes(launcher_bytes)

    for role, pid in (("host", 1001), ("client", 1002)):
        marker = root / role / "detector" / "process-exit.ini"
        write_ini(marker, {
            "schema_version": 3, "status": "zero_exit", "role": role,
            "pid": pid, "exit_code": 0, "utc_unix_ms": 1784332801000 + pid,
            "execution_profile": "release_uninstrumented_v1",
            "detector_contract": "none",
            "memory_safety_contract": "external_process_resource_sampling_v1",
            "process_exit_observed": 1,
            "process_handle_retained_until_exit": 1,
            "process_image_verified_at_launch": 1,
            "asan_dynamic_runtime_loaded": 0,
            "asan_options_injected": 0,
            "process_image": game_exe,
        })

    plan_path = root / "capture-plan.json"
    plan = json.loads(plan_path.read_text(encoding="utf-8"))
    plan["schema_version"] = 2
    plan["mode"] = "emulator_proxy_dual_direct_release"
    plan["execution_profile"] = "release_uninstrumented_v1"
    plan["prepare_options"]["execution_profile"] = "release_uninstrumented_v1"
    plan["expected_sha256"] = dict(evidence.EXPECTED_RELEASE_CONTROLLER_SHA256)
    plan["preexisting_asan_runtime"] = baseline
    plan["game_paths"] = {
        "game_exe": str(game_exe), "renamed_emulator": str(renamed_emulator),
    }
    plan["artifact_paths"].update({
        "launcher": str(launcher_path),
        "host_process_exit_marker": str(root / "host" / "detector" /
                                         "process-exit.ini"),
        "client_process_exit_marker": str(root / "client" / "detector" /
                                           "process-exit.ini"),
    })
    plan["launcher_contract"].update({
        "launcher_binary": {
            "sha256": evidence.EXPECTED_RELEASE_CONTROLLER_SHA256["launcher"],
            "byte_count": evidence.EXPECTED_LAUNCHER_BYTE_COUNT,
        },
        "window_maintenance": {
            "activation": "non_activating", "positioning": "synchronous",
            "outer_size": "dpi_aware_for_exact_1280x720_client",
            "exact_match_fast_path": "read_only_no_window_messages",
        },
        "final_window_verification": {
            "timing": "before_launched_manifest", "shared_readiness_deadline_ms": 300000,
            "poll_interval_ms": 1000, "window_rediscovery": "both_roles_every_poll",
            "success_condition": "both_exact_contracts_in_same_poll",
            "process_exit_or_image_mismatch": "immediate_failure",
            "retained_process_handle_active": True,
            "process_image_matches_requested_executable": True,
            "current_visible_top_level_hwnd_required": True,
            "exact_client_size": {"width": 1280, "height": 720},
            "both_client_corners_inside_selected_rcWork": True,
            "MonitorFromWindow_matches_selected_HMONITOR": True,
        },
        "failed_launch_manifest": {
            "schema_version": 3,
            "field_set": [
                "schema_version", "status", "mode", "utc_unix_ms",
                "host_pid", "client_pid", "error", "execution_profile",
                "detector_contract", "memory_safety_contract", "asan_runtime_required",
                "asan_options_injected", "host_asan_dynamic_runtime_loaded",
                "client_asan_dynamic_runtime_loaded",
            ],
            "prelaunch_pids": "both_zero",
            "post_creation_geometry_failure_pids": (
                "both_distinct_launcher_owned_uint32_process_ids"),
            "semantic_claim": "diagnostic_only",
        },
        "execution_profile": "release_uninstrumented_v1",
        "detector_contract": "none",
        "memory_safety_contract": "external_process_resource_sampling_v1",
        "asan_runtime_required": False,
        "asan_options_injected": False,
        "asan_dynamic_runtime_loaded_required": False,
        "process_exit": {
            "marker_schema_version": 3,
            "monitor": "launcher_retained_process_handles",
            "host_marker": str(root / "host" / "detector" / "process-exit.ini"),
            "client_marker": str(root / "client" / "detector" / "process-exit.ini"),
            "detector_semantic_claim": "none",
        },
    })
    plan_path.write_text(json.dumps(plan, indent=2), encoding="utf-8")

    write_ini(root / "launch" / "launch-manifest.ini", {
        "schema_version": 3, "status": "launched",
        "mode": "emulator_proxy_dual_direct_release",
        "utc_unix_ms": 1784332800000, "host_pid": 1001, "client_pid": 1002,
        "execution_profile": "release_uninstrumented_v1",
        "detector_contract": "none",
        "memory_safety_contract": "external_process_resource_sampling_v1",
        "asan_runtime_required": 0, "asan_options_injected": 0,
        "host_asan_dynamic_runtime_loaded": 0,
        "client_asan_dynamic_runtime_loaded": 0,
        "host_process_exit_marker": root / "host" / "detector" / "process-exit.ini",
        "client_process_exit_marker": root / "client" / "detector" / "process-exit.ini",
        "host_process_image": game_exe, "client_process_image": game_exe,
        "process_exit_monitor": "launcher_retained_process_handles",
    })

    state_path = root / "m6-controller-state.json"
    state = json.loads(state_path.read_text(encoding="utf-8"))
    state.pop("integrity_sha256", None)
    state["schema_version"] = 2
    state["status"] = "finalized"
    state["expected_sha256"] = dict(evidence.EXPECTED_RELEASE_CONTROLLER_SHA256)
    state["preexisting_asan_runtime"] = baseline
    state["prepare_options"] = plan["prepare_options"]
    state["artifact_paths"] = plan["artifact_paths"]
    state["bindings"] = {
        "capture_plan": hashlib.sha256(plan_path.read_bytes()).hexdigest().upper(),
        "launcher": hashlib.sha256(launcher_bytes).hexdigest().upper(),
    }
    state_path.write_text(json.dumps(state, indent=2), encoding="utf-8")

    memory_contract = {
        "execution_profile": "release_uninstrumented_v1",
        "detector_contract": "none",
        "memory_safety_contract": "external_process_resource_sampling_v1",
        "live_game_emulator_instrumented": False,
        "asan_runtime_deployed": False,
        "asan_options_injected": False,
        "preexisting_asan_runtime_unchanged": baseline,
        "release_emulator": {
            "deployed_path": str(renamed_emulator),
            "sha256": evidence.EXPECTED_RELEASE_CONTROLLER_SHA256["emulator"],
        },
        "launcher_attestation": {
            "launch_manifest_schema_version": 3,
            "process_exit_marker_schema_version": 3,
            "process_exit_monitor": "launcher_retained_process_handles",
            "required_process_exit_observed_flag": "1",
            "required_process_handle_retained_until_exit_flag": "1",
            "required_process_image_verified_at_launch_flag": "1",
            "required_asan_dynamic_runtime_loaded_flag": "0",
            "required_asan_options_injected_flag": "0",
        },
        "roles": {
            role: {
                "exit_marker": str(root / role / "detector" / "process-exit.ini"),
                "process_image": str(game_exe),
            }
            for role in ("host", "client")
        },
        "external_sampling_boundary": (
            "Working-set/private-bytes/handle sampling and its semantic bounds are "
            "validated outside this controller artifact root; this controller makes no "
            "resource-bound pass claim."),
    }
    manifest_path = root / "audit" / "final-manifest.json"
    manifest_path.parent.mkdir(exist_ok=True)
    manifest_path.write_text(json.dumps({
        "artifact_kind": "ror2_m6_final_manifest", "schema_version": 2,
        "artifact_root": str(root), "execution_profile": "release_uninstrumented_v1",
        "expected_sha256": dict(evidence.EXPECTED_RELEASE_CONTROLLER_SHA256),
        "capture_plan_sha256": state["bindings"]["capture_plan"],
        "detector_contract": "none", "memory_safety_contract": memory_contract,
        "missing_expected_artifacts": [], "artifacts": [],
    }, indent=2), encoding="utf-8")
    refresh_release_final_manifest(root)


def write_external_safety_fixture(
        directory: pathlib.Path, resource_path: pathlib.Path) -> tuple[pathlib.Path, dict[str, str]]:
    directory.mkdir(parents=True)
    binary_dir = directory / "binaries"
    detector_dir = directory / "harness-detector"
    binary_dir.mkdir()
    detector_dir.mkdir()
    emulator = binary_dir / "EOSSDK-Win64-Shipping.dll"
    runtime = binary_dir / "clang_rt.asan_dynamic-x86_64.dll"
    lobby_node = binary_dir / "lobby_node.exe"
    canary_binary = binary_dir / "asan_scoped_canary.exe"
    emulator.write_bytes(b"instrumented-emulator-fixture")
    runtime.write_bytes(b"asan-runtime-fixture")
    lobby_node.write_bytes(b"uninstrumented-lobby-node-fixture")
    canary_binary.write_bytes(b"instrumented-uaf-canary-fixture")
    hashes = {
        "emulator": hashlib.sha256(emulator.read_bytes()).hexdigest().upper(),
        "runtime": hashlib.sha256(runtime.read_bytes()).hexdigest().upper(),
        "node": hashlib.sha256(lobby_node.read_bytes()).hexdigest().upper(),
        "canary": hashlib.sha256(canary_binary.read_bytes()).hexdigest().upper(),
    }

    pids = {"host": 41001, "client": 41002}
    pid_logs: dict[str, object] = {}
    for role, pid in pids.items():
        path = detector_dir / f"asan.{pid}"
        path.write_bytes(
            f"=={pid}==AddressSanitizer Init done\n".encode("ascii"))
        pid_logs[role] = {
            "pid": pid, "file": str(path),
            "sha256": hashlib.sha256(path.read_bytes()).hexdigest().upper(),
        }

    cycles = []
    role_ends: dict[str, list[int]] = {"host": [], "client": []}
    for cycle in range(1, 41):
        role_samples = {}
        for role, base in (("host", 90_000_000), ("client", 75_000_000)):
            end = base + cycle * 1000
            role_ends[role].append(end)
            role_samples[role] = {
                "cap_bytes": 536870912, "cap_exceeded": False, "cycle": cycle,
                "duration_ms": 250, "end_resident_bytes": end,
                "lifetime_os_peak_resident_bytes_at_end": end + 4096,
                "metric": "working_set_bytes", "peak_observed_resident_bytes": end,
                "sample_count": 6, "sample_interval_ms": 50,
                "start_resident_bytes": end - 1000,
            }
        cycles.append({
            "callback_notification_counts": {"host": 10, "client": 7},
            "copy_details_result_code": 18, "cycle": cycle,
            "lobby_absent_after_teardown": {"host": True, "client": True},
            "lobby_id": f"{cycle:032x}",
            "process_memory": {"roles": role_samples, "scope": "fixture"},
            "run_id": f"fixture-{cycle}", "status": "passed",
        })
    plateau = {}
    for role, values in role_ends.items():
        observed = values[32:40]
        plateau[role] = {
            "end_resident_range_bytes": max(observed) - min(observed),
            "first_cycle": 33, "last_cycle": 40,
            "maximum_allowed_range_bytes": 16 * 1024 * 1024,
            "maximum_end_resident_bytes": max(observed),
            "minimum_end_resident_bytes": min(observed),
            "net_end_resident_change_bytes": observed[-1] - observed[0],
            "observed_cycles": 8, "warmup_cycles": 32,
        }
    harness_manifest = directory / "harness-manifest.json"
    harness_manifest.write_text(json.dumps({
        "artifact_directory": "runs/run-001", "artifact_errors": [],
        "completed_cycles": 40, "completed_utc": "2026-07-21T00:00:01Z",
        "cycles": cycles, "identities": {},
        "input_binaries": {
            "eos_dll": {"bytes": emulator.stat().st_size,
                        "name": emulator.name, "sha256": hashes["emulator"].lower()},
            "lobby_node": {"bytes": lobby_node.stat().st_size,
                           "name": lobby_node.name, "sha256": hashes["node"].lower()},
        },
        "memory_plateau": plateau, "mode": "same_process_multi_cycle",
        "oracle_provenance": {}, "process_memory": {"roles": {}, "scope": "fixture"},
        "processes": {
            role: {"pid": pid, "same_process_for_all_cycles": True}
            for role, pid in pids.items()
        },
        "requested_cycles": 40, "roles": {}, "schema_version": 1,
        "started_utc": "2026-07-21T00:00:00Z", "status": "passed",
        "suite_id": "fixture-40-cycle",
    }, indent=2), encoding="utf-8")
    canary_log = directory / "canary.log"
    canary_log.write_bytes(
        b"AddressSanitizer Init done\n"
        b"ERROR: AddressSanitizer: heap-use-after-free\n"
        b"SUMMARY: AddressSanitizer: heap-use-after-free\n"
        b"ABORTING\n")
    external = directory / "external-safety.json"
    external.write_text(json.dumps({
        "artifact_kind": "ror2_m6_external_safety_evidence", "schema_version": 1,
        "contract": "ror2_m6_external_safety_evidence_v1",
        "live_release": {
            "execution_profile": "release_uninstrumented_v1",
            "live_game_emulator_instrumented": False,
            "asan_runtime_deployed": False, "asan_options_injected": False,
            "resource_evidence_file": str(resource_path),
            "resource_evidence_sha256": hashlib.sha256(
                resource_path.read_bytes()).hexdigest().upper(),
            "required_resource_sample_points_per_role": 11,
        },
        "asan_harness": {
            "manifest_file": str(harness_manifest),
            "manifest_sha256": hashlib.sha256(
                harness_manifest.read_bytes()).hexdigest().upper(),
            "instrumented_emulator_file": str(emulator),
            "instrumented_emulator_sha256": hashes["emulator"],
            "asan_runtime_file": str(runtime), "asan_runtime_sha256": hashes["runtime"],
            "uninstrumented_lobby_node_file": str(lobby_node),
            "uninstrumented_lobby_node_sha256": hashes["node"],
            "pid_logs": pid_logs,
        },
        "uaf_canary": {
            "binary_file": str(canary_binary), "binary_sha256": hashes["canary"],
            "runtime_file": str(runtime), "runtime_sha256": hashes["runtime"],
            "log_file": str(canary_log),
            "log_sha256": hashlib.sha256(canary_log.read_bytes()).hexdigest().upper(),
            "observed_exit_code": 3,
        },
    }, indent=2), encoding="utf-8")
    return external, hashes


class M6EvidenceTests(unittest.TestCase):
    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = pathlib.Path(self.temporary.name).resolve() / "capture"
        self.root.mkdir()

    def criterion(self, report: dict[str, object], identifier: str) -> dict[str, object]:
        definition = report["definition_of_done"]
        assert isinstance(definition, dict)
        criteria = definition["criteria"]
        assert isinstance(criteria, list)
        return next(item for item in criteria
                    if isinstance(item, dict) and item["criterion"] == identifier)

    def test_ten_explicit_cycles_pass_first_twelve_but_arbitrary_uaf_text_is_unproven(self) -> None:
        create_capture(self.root)
        resource = self.root.parent / "resource.json"
        write_resource(resource)
        report = evidence.analyze_capture(self.root, resource)
        self.assertEqual(report["cycle_count_observed"], 10)
        self.assertEqual(report["selected_consecutive_cycles"], list(range(1, 11)))
        self.assertEqual(report["capture_state"]["control_binding"]["status"], "passed")
        self.assertEqual(len(report["definition_of_done"]["criteria"]), 13)
        self.assertEqual(report["definition_of_done"]["overall_status"], "unproven")
        self.assertTrue(all(
            item["status"] == "passed"
            for item in report["definition_of_done"]["criteria"][:12]))
        safety = report["definition_of_done"]["criteria"][12]
        self.assertEqual(safety["status"], "unproven")
        self.assertEqual(safety["subclaims"]["use_after_free_detector"], "unproven")
        self.assertIn(
            "not the controller-bound per-role native ASan contract",
            safety["resource_evidence"]["observations"]
                  ["use_after_free_detector"]["admissibility"])
        self.assertTrue(all(cycle["status"] == "passed" for cycle in report["cycles"]))
        self.assertNotIn("claims-pass.png", json.dumps(report).lower())

    def test_schema_v2_native_asan_chain_can_complete_criterion_thirteen(self) -> None:
        launcher_bytes = b"native-launcher-fixture".ljust(
            evidence.EXPECTED_LAUNCHER_BYTE_COUNT, b"\0")
        launcher_sha = hashlib.sha256(launcher_bytes).hexdigest().upper()
        with mock.patch.dict(
                evidence.EXPECTED_CONTROLLER_SHA256, {"launcher": launcher_sha}):
            create_capture(self.root)
            upgrade_capture_to_native_asan_v2(self.root, launcher_bytes)
            resource = self.root.parent / "resource.json"
            write_resource(resource)

            report = evidence.analyze_capture(self.root, resource)

        safety = self.criterion(
            report, "no_crash_deadlock_use_after_free_or_unbounded_growth")
        native = safety["resource_evidence"]["observations"]["native_asan_detector"]
        self.assertEqual(report["evidence_integrity"]["status"], "passed")
        self.assertEqual(report["definition_of_done"]["overall_status"], "passed")
        self.assertEqual(safety["status"], "passed")
        self.assertEqual(safety["subclaims"]["use_after_free_detector"], "passed")
        self.assertEqual(safety["subclaims"]["native_detector_evidence_integrity"], "passed")
        self.assertEqual(native["status"], "passed")
        self.assertEqual(native["contract"], "asan_dynamic_native_log_v1")
        self.assertEqual(set(native["roles"]), {"host", "client"})
        for role in ("host", "client"):
            self.assertEqual(native["roles"][role]["status"], "passed")
            self.assertEqual(native["roles"][role]["initialization_marker_count"], 1)
            self.assertEqual(native["roles"][role]["finding_marker_count"], 0)

    def test_release_v3_external_safety_chain_completes_criterion_thirteen(self) -> None:
        create_capture(self.root)
        resource = self.root.parent / "resource.json"
        write_resource(resource)
        external, hashes = write_external_safety_fixture(
            self.root.parent / "external-safety", resource)
        launcher_bytes = b"release-launcher-fixture".ljust(
            evidence.EXPECTED_LAUNCHER_BYTE_COUNT, b"\0")
        launcher_sha = hashlib.sha256(launcher_bytes).hexdigest().upper()
        with (mock.patch.dict(
                    evidence.EXPECTED_RELEASE_CONTROLLER_SHA256,
                    {"launcher": launcher_sha}),
              mock.patch.dict(
                    evidence.EXPECTED_CONTROLLER_SHA256,
                    {"emulator": hashes["emulator"], "asan_runtime": hashes["runtime"]}),
              mock.patch.object(
                    evidence, "EXPECTED_UNINSTRUMENTED_LOBBY_NODE_SHA256", hashes["node"]),
              mock.patch.object(evidence, "EXPECTED_UAF_CANARY_SHA256", hashes["canary"])):
            upgrade_capture_to_release_v3(self.root, launcher_bytes)
            report = evidence.analyze_capture(self.root, resource, external)

        safety = self.criterion(
            report, "no_crash_deadlock_use_after_free_or_unbounded_growth")
        release_exit = safety["resource_evidence"]["observations"][
            "release_process_exit"]
        external_result = safety["resource_evidence"]["observations"][
            "external_safety"]
        self.assertEqual(report["evidence_integrity"]["status"], "passed")
        self.assertEqual(report["definition_of_done"]["overall_status"], "passed")
        self.assertEqual(safety["status"], "passed")
        self.assertEqual(release_exit["status"], "passed")
        self.assertFalse(release_exit["live_game_emulator_instrumented"])
        self.assertEqual(external_result["status"], "passed")
        self.assertEqual(
            external_result["subclaims"]["same_process_forty_cycle_asan_harness"],
            "passed")
        self.assertEqual(
            external_result["subclaims"]["deliberate_heap_uaf_canary"], "passed")
        for role in ("host", "client"):
            observed = external_result["observations"]["asan_harness"]["pid_logs"][role]
            self.assertEqual(observed["initialization_marker_count"], 1)
            self.assertEqual(observed["finding_marker_count"], 0)
        self.assertEqual(
            external_result["observations"]["uaf_canary"]["marker_counts"], {
                "initialization": 1, "error": 1, "summary": 1, "aborting": 1,
            })

    def test_release_v3_exit_reconciliation_preserves_failed_wait(self) -> None:
        create_capture(self.root)
        resource = self.root.parent / "resource-failed-wait.json"
        write_failed_wait_resource(resource)
        external, hashes = write_external_safety_fixture(
            self.root.parent / "external-reconciliation", resource)
        launcher_bytes = b"release-launcher-fixture".ljust(
            evidence.EXPECTED_LAUNCHER_BYTE_COUNT, b"\0")
        launcher_sha = hashlib.sha256(launcher_bytes).hexdigest().upper()
        with (mock.patch.dict(
                    evidence.EXPECTED_RELEASE_CONTROLLER_SHA256,
                    {"launcher": launcher_sha}),
              mock.patch.dict(
                    evidence.EXPECTED_CONTROLLER_SHA256,
                    {"emulator": hashes["emulator"], "asan_runtime": hashes["runtime"]}),
              mock.patch.object(
                    evidence, "EXPECTED_UNINSTRUMENTED_LOBBY_NODE_SHA256", hashes["node"]),
              mock.patch.object(evidence, "EXPECTED_UAF_CANARY_SHA256", hashes["canary"])):
            upgrade_capture_to_release_v3(self.root, launcher_bytes)
            set_release_marker_elapsed(self.root, resource)
            sidecar = write_exit_reconciliation_fixture(
                self.root.parent / "exit-reconciliation.json", self.root, resource)
            resource_sha = hashlib.sha256(resource.read_bytes()).hexdigest().upper()
            final_path = self.root / "audit" / "final-manifest.json"
            final_sha = hashlib.sha256(final_path.read_bytes()).hexdigest().upper()

            without = evidence.analyze_capture(self.root, resource, external)
            report = evidence.analyze_capture(self.root, resource, external, sidecar)

        self.assertEqual(hashlib.sha256(resource.read_bytes()).hexdigest().upper(), resource_sha)
        self.assertEqual(hashlib.sha256(final_path.read_bytes()).hexdigest().upper(), final_sha)
        without_safety = self.criterion(
            without, "no_crash_deadlock_use_after_free_or_unbounded_growth")
        self.assertEqual(without_safety["status"], "failed")
        self.assertEqual(
            without_safety["resource_evidence"]["subclaims"]["deadlock_watchdog"],
            "failed")

        safety = self.criterion(
            report, "no_crash_deadlock_use_after_free_or_unbounded_growth")
        reconciliation = safety["resource_evidence"]["observations"][
            "exit_reconciliation"]
        self.assertEqual(
            reconciliation["contract"],
            "ror2_m6_launcher_retained_exit_reconciliation_v1")
        self.assertEqual(reconciliation["status"], "passed", reconciliation["errors"])
        self.assertEqual(reconciliation["errors"], [])
        self.assertEqual(
            reconciliation["subclaims"]["original_failed_wait_preserved"], "passed")
        self.assertEqual(
            reconciliation["subclaims"]["launcher_retained_bounded_exit"], "passed")
        self.assertEqual(
            reconciliation["observations"]["original_failed_wait"]["status"], "failed")
        self.assertEqual(
            reconciliation["observations"]["original_failed_wait"]["timeout_seconds"],
            180.0)
        self.assertEqual(
            reconciliation["observations"]["original_failed_wait"]
                          ["resource_updated_utc"],
            json.loads(resource.read_text(encoding="utf-8"))["updated_utc"])
        self.assertEqual(
            reconciliation["observations"]["marker_elapsed_from_cycle_10_us"],
            {"host": 423_000_000, "client": 423_002_000})
        self.assertTrue(all(
            role["marker_utc_unix_ms"] * 1000 >
            reconciliation["observations"]["resource_updated_time_us"]
            for role in reconciliation["observations"]["roles"].values()))
        self.assertEqual(
            safety["resource_evidence"]["subclaims"]["deadlock_watchdog"], "failed")
        self.assertEqual(
            without_safety["resource_evidence"]["subclaims"]
                          ["clean_process_termination"],
            "unproven")
        self.assertEqual(
            without_safety["resource_evidence"]["observations"]
                          ["exit_reconciliation"]["status"],
            "unproven")
        self.assertEqual(safety["subclaims"]["clean_process_termination"], "passed")
        self.assertEqual(
            safety["subclaims"]["no_deadlock_during_observed_ten_cycle_interval"],
            "passed")
        self.assertEqual(
            safety["subclaims"]["exit_reconciliation_evidence_integrity"], "passed")
        self.assertEqual(safety["status"], "passed")
        self.assertEqual(report["evidence_integrity"]["status"], "passed")
        self.assertEqual(report["definition_of_done"]["overall_status"], "passed")

    def test_release_exit_reconciliation_fails_closed(self) -> None:
        cases = {
            "extra_field": "inexact field set",
            "contract": "kind/schema/contract is invalid",
            "resource_hash": "original_resource_evidence hash mismatch",
            "resource_path": "path does not match its authoritative input",
            "controller_state_hash": "controller_state hash mismatch",
            "final_manifest_hash": "final_manifest hash mismatch",
            "launch_manifest_hash": "launch_manifest hash mismatch",
            "marker_hash": "host_process_exit_marker hash mismatch",
            "run_id": "run_id does not match",
            "artifact_root": "artifact_root does not match",
            "not_finalized": "finalized current-schema Release binding",
            "failed_wait": "does not exactly preserve",
            "failed_wait_resource_updated_utc": "does not exactly preserve",
            "partial_exit_codes": "does not exactly preserve",
            "forced_resource_termination": "does not exactly preserve",
            "ui_attestation": "normal UI exit",
            "forced_attestation": "normal UI exit",
            "pid": "PID/process identity binding is invalid",
            "image": "PID/process identity binding is invalid",
            "nonzero_exit": "retained-handle zero exit",
            "unbounded_resource": "bounded eleven-point resource series",
            "tick_progress": "later-Tick terminal progress chains",
            "global_callback_boundary": "globally valid later-Tick callback boundaries",
            "trace_shutdown": "normally closed proxy and lifecycle traces",
            "before_anchor": "not after the recorded failure and within 3600 seconds",
            "before_recorded_failure": (
                "not after the recorded failure and within 3600 seconds"),
            "over_limit": "not after the recorded failure and within 3600 seconds",
        }
        for case, expected_error in cases.items():
            with self.subTest(case=case):
                if self.root.exists():
                    shutil.rmtree(self.root)
                self.root.mkdir()
                create_capture(
                    self.root,
                    inline_update_after_cycles=(case == "global_callback_boundary"))
                resource = self.root.parent / f"resource-reconciliation-{case}.json"
                write_failed_wait_resource(resource)
                if case == "unbounded_resource":
                    resource_document = json.loads(resource.read_text(encoding="utf-8"))
                    resource_document["roles"]["host"]["samples"][10][
                        "private_bytes"] += 2_000_000
                    resource.write_text(
                        json.dumps(resource_document, indent=2), encoding="utf-8")
                elif case == "partial_exit_codes":
                    resource_document = json.loads(resource.read_text(encoding="utf-8"))
                    resource_document["deadlock_watchdog"]["observed_exit_codes"][
                        "host"] = 0
                    resource.write_text(
                        json.dumps(resource_document, indent=2), encoding="utf-8")
                elif case == "forced_resource_termination":
                    resource_document = json.loads(resource.read_text(encoding="utf-8"))
                    resource_document["roles"]["host"]["termination"] = {
                        "observed": True, "exit_code": 0, "forced": True,
                    }
                    resource.write_text(
                        json.dumps(resource_document, indent=2), encoding="utf-8")
                if case in {"tick_progress", "trace_shutdown"}:
                    host_proxy = self.root / "host" / "logs" / "proxy.jsonl"
                    host_events = read_jsonl(host_proxy)
                    if case == "tick_progress":
                        terminal = next(
                            event for event in reversed(host_events)
                            if event["function"] == "EOS_Lobby_DestroyLobby" and
                            event["direction"] == "callback")
                        terminal["tick_order"] = None
                    else:
                        host_events = [
                            event for event in host_events
                            if event["function"] != "EOS_Shutdown"
                        ]
                    write_jsonl(host_proxy, host_events)
                external, hashes = write_external_safety_fixture(
                    self.root.parent / f"external-reconciliation-{case}", resource)
                launcher_bytes = b"release-launcher-fixture".ljust(
                    evidence.EXPECTED_LAUNCHER_BYTE_COUNT, b"\0")
                launcher_sha = hashlib.sha256(launcher_bytes).hexdigest().upper()
                with (mock.patch.dict(
                            evidence.EXPECTED_RELEASE_CONTROLLER_SHA256,
                            {"launcher": launcher_sha}),
                      mock.patch.dict(
                            evidence.EXPECTED_CONTROLLER_SHA256,
                            {"emulator": hashes["emulator"],
                             "asan_runtime": hashes["runtime"]}),
                      mock.patch.object(
                            evidence, "EXPECTED_UNINSTRUMENTED_LOBBY_NODE_SHA256",
                            hashes["node"]),
                      mock.patch.object(
                            evidence, "EXPECTED_UAF_CANARY_SHA256", hashes["canary"])):
                    upgrade_capture_to_release_v3(self.root, launcher_bytes)
                    if case == "before_anchor":
                        set_release_marker_elapsed(self.root, resource, -1, 423_002)
                    elif case == "before_recorded_failure":
                        # The marker is after cycle 10, but still precedes the resource
                        # sampler's recorded 180-second timeout.
                        set_release_marker_elapsed(
                            self.root, resource, 179_999, 423_002)
                    elif case == "over_limit":
                        set_release_marker_elapsed(
                            self.root, resource, 3_600_001, 423_002)
                    else:
                        set_release_marker_elapsed(self.root, resource)
                    if case == "nonzero_exit":
                        marker_path = self.root / "host" / "detector" / "process-exit.ini"
                        values = {}
                        for line in marker_path.read_text(encoding="utf-8").splitlines():
                            key, value = line.split("=", 1)
                            values[key] = value
                        values["status"] = "nonzero_exit"
                        values["exit_code"] = "1"
                        write_ini(marker_path, values)
                        refresh_release_final_manifest(self.root)
                    if case == "not_finalized":
                        _rewrite_state_integrity(self.root, status="restored")
                    sidecar = write_exit_reconciliation_fixture(
                        self.root.parent / f"exit-reconciliation-{case}.json",
                        self.root, resource)
                    document = json.loads(sidecar.read_text(encoding="utf-8"))
                    if case == "extra_field":
                        document["unexpected"] = True
                    elif case == "contract":
                        document["contract"] = "ror2_m6_exit_reconciliation_v1"
                    elif case == "resource_hash":
                        document["original_resource_evidence"]["sha256"] = "0" * 64
                    elif case == "resource_path":
                        copied_resource = self.root.parent / (
                            f"copied-resource-reconciliation-{case}.json")
                        shutil.copyfile(resource, copied_resource)
                        document["original_resource_evidence"]["file"] = str(
                            copied_resource)
                    elif case == "controller_state_hash":
                        document["finalized_capture"]["controller_state"]["sha256"] = "0" * 64
                    elif case == "final_manifest_hash":
                        document["finalized_capture"]["final_manifest"]["sha256"] = "0" * 64
                    elif case == "launch_manifest_hash":
                        document["finalized_capture"]["launch_manifest"]["sha256"] = "0" * 64
                    elif case == "marker_hash":
                        document["finalized_capture"]["roles"]["host"][
                            "process_exit_marker"]["sha256"] = "0" * 64
                    elif case == "run_id":
                        document["run_id"] = "another-run"
                    elif case == "artifact_root":
                        document["artifact_root"] = str(self.root.parent / "another-capture")
                    elif case == "failed_wait":
                        document["original_failed_wait"]["status"] = "passed"
                    elif case == "failed_wait_resource_updated_utc":
                        document["original_failed_wait"]["resource_updated_utc"] = (
                            "2026-07-18T00:00:00Z")
                    elif case == "ui_attestation":
                        document["operator_attestation"]["normal_ui_exit_observed"] = False
                    elif case == "forced_attestation":
                        document["operator_attestation"]["forced_or_killed"] = True
                    elif case == "pid":
                        document["finalized_capture"]["roles"]["host"]["pid"] = 9999
                    elif case == "image":
                        document["finalized_capture"]["roles"]["host"][
                            "process_identity"]["image_path"] = r"C:\Games\Other.exe"
                    sidecar.write_text(json.dumps(document, indent=2), encoding="utf-8")
                    report = evidence.analyze_capture(
                        self.root, resource, external, sidecar)

                safety = self.criterion(
                    report, "no_crash_deadlock_use_after_free_or_unbounded_growth")
                reconciliation = safety["resource_evidence"]["observations"][
                    "exit_reconciliation"]
                self.assertEqual(reconciliation["status"], "failed")
                self.assertTrue(reconciliation["errors"])
                self.assertTrue(any(
                    expected_error.lower() in error.lower()
                    for error in reconciliation["errors"]), reconciliation["errors"])
                self.assertEqual(
                    safety["subclaims"]["exit_reconciliation_evidence_integrity"],
                    "failed")
                self.assertEqual(safety["status"], "failed")
                self.assertEqual(report["evidence_integrity"]["status"], "failed")
                self.assertEqual(report["definition_of_done"]["overall_status"], "failed")

    def test_release_v3_without_external_safety_stays_unproven(self) -> None:
        create_capture(self.root)
        resource = self.root.parent / "resource.json"
        write_resource(resource)
        launcher_bytes = b"release-launcher-fixture".ljust(
            evidence.EXPECTED_LAUNCHER_BYTE_COUNT, b"\0")
        launcher_sha = hashlib.sha256(launcher_bytes).hexdigest().upper()
        with mock.patch.dict(
                evidence.EXPECTED_RELEASE_CONTROLLER_SHA256,
                {"launcher": launcher_sha}):
            upgrade_capture_to_release_v3(self.root, launcher_bytes)
            report = evidence.analyze_capture(self.root, resource)

        safety = self.criterion(
            report, "no_crash_deadlock_use_after_free_or_unbounded_growth")
        self.assertEqual(report["evidence_integrity"]["status"], "passed")
        self.assertEqual(safety["status"], "unproven")
        self.assertEqual(
            safety["subclaims"]["external_safety_evidence_integrity"], "unproven")

    def test_release_external_safety_rehashes_and_semantically_checks_files(self) -> None:
        cases = (
            "harness_cycle_removed", "harness_huge_end_resident",
            "canary_unrecognized_option", "pid_log_finding",
        )
        for case in cases:
            with self.subTest(case=case):
                if self.root.exists():
                    shutil.rmtree(self.root)
                self.root.mkdir()
                create_capture(self.root)
                resource = self.root.parent / f"resource-{case}.json"
                write_resource(resource)
                external, hashes = write_external_safety_fixture(
                    self.root.parent / f"external-{case}", resource)
                document = json.loads(external.read_text(encoding="utf-8"))
                if case == "harness_cycle_removed":
                    manifest_path = pathlib.Path(
                        document["asan_harness"]["manifest_file"])
                    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
                    manifest["cycles"].pop()
                    manifest_path.write_text(json.dumps(manifest, indent=2), encoding="utf-8")
                    document["asan_harness"]["manifest_sha256"] = hashlib.sha256(
                        manifest_path.read_bytes()).hexdigest().upper()
                elif case == "harness_huge_end_resident":
                    manifest_path = pathlib.Path(
                        document["asan_harness"]["manifest_file"])
                    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
                    sample = manifest["cycles"][0]["process_memory"]["roles"]["host"]
                    sample["end_resident_bytes"] = sample["cap_bytes"] + 1
                    manifest_path.write_text(json.dumps(manifest, indent=2), encoding="utf-8")
                    document["asan_harness"]["manifest_sha256"] = hashlib.sha256(
                        manifest_path.read_bytes()).hexdigest().upper()
                elif case == "canary_unrecognized_option":
                    log_path = pathlib.Path(document["uaf_canary"]["log_file"])
                    log_path.write_bytes(
                        log_path.read_bytes() + b"WARNING: found 1 unrecognized flag(s)\n")
                    document["uaf_canary"]["log_sha256"] = hashlib.sha256(
                        log_path.read_bytes()).hexdigest().upper()
                else:
                    log_path = pathlib.Path(
                        document["asan_harness"]["pid_logs"]["host"]["file"])
                    log_path.write_bytes(
                        log_path.read_bytes() +
                        b"ERROR: AddressSanitizer: heap-use-after-free\n")
                    document["asan_harness"]["pid_logs"]["host"][
                        "sha256"] = hashlib.sha256(log_path.read_bytes()).hexdigest().upper()
                external.write_text(json.dumps(document, indent=2), encoding="utf-8")
                launcher_bytes = b"release-launcher-fixture".ljust(
                    evidence.EXPECTED_LAUNCHER_BYTE_COUNT, b"\0")
                launcher_sha = hashlib.sha256(launcher_bytes).hexdigest().upper()
                with (mock.patch.dict(
                            evidence.EXPECTED_RELEASE_CONTROLLER_SHA256,
                            {"launcher": launcher_sha}),
                      mock.patch.dict(
                            evidence.EXPECTED_CONTROLLER_SHA256,
                            {"emulator": hashes["emulator"],
                             "asan_runtime": hashes["runtime"]}),
                      mock.patch.object(
                            evidence, "EXPECTED_UNINSTRUMENTED_LOBBY_NODE_SHA256",
                            hashes["node"]),
                      mock.patch.object(
                            evidence, "EXPECTED_UAF_CANARY_SHA256", hashes["canary"])):
                    upgrade_capture_to_release_v3(self.root, launcher_bytes)
                    report = evidence.analyze_capture(self.root, resource, external)

                safety = self.criterion(
                    report, "no_crash_deadlock_use_after_free_or_unbounded_growth")
                external_result = safety["resource_evidence"]["observations"][
                    "external_safety"]
                self.assertEqual(external_result["status"], "failed")
                self.assertEqual(safety["status"], "failed")
                self.assertEqual(report["evidence_integrity"]["status"], "failed")

    def test_release_v3_rejects_positive_live_asan_attestation(self) -> None:
        create_capture(self.root)
        resource = self.root.parent / "resource.json"
        write_resource(resource)
        launcher_bytes = b"release-launcher-fixture".ljust(
            evidence.EXPECTED_LAUNCHER_BYTE_COUNT, b"\0")
        launcher_sha = hashlib.sha256(launcher_bytes).hexdigest().upper()
        with mock.patch.dict(
                evidence.EXPECTED_RELEASE_CONTROLLER_SHA256,
                {"launcher": launcher_sha}):
            upgrade_capture_to_release_v3(self.root, launcher_bytes)
            launch_path = self.root / "launch" / "launch-manifest.ini"
            launch_path.write_text(
                launch_path.read_text(encoding="utf-8").replace(
                    "host_asan_dynamic_runtime_loaded=0",
                    "host_asan_dynamic_runtime_loaded=1"), encoding="utf-8")
            refresh_release_final_manifest(self.root)
            report = evidence.analyze_capture(self.root, resource)

        self.assertEqual(report["capture_state"]["control_binding"]["status"], "failed")
        self.assertEqual(report["definition_of_done"]["overall_status"], "failed")

    def test_schema_v2_asan_execution_profiles_must_explicitly_agree(self) -> None:
        create_capture(self.root)
        resource = self.root.parent / "resource-profile-mismatch.json"
        write_resource(resource)
        launcher_bytes = b"native-launcher-fixture".ljust(
            evidence.EXPECTED_LAUNCHER_BYTE_COUNT, b"\0")
        launcher_sha = hashlib.sha256(launcher_bytes).hexdigest().upper()
        with mock.patch.dict(
                evidence.EXPECTED_CONTROLLER_SHA256, {"launcher": launcher_sha}):
            upgrade_capture_to_native_asan_v2(self.root, launcher_bytes)
            plan_path = self.root / "capture-plan.json"
            plan = json.loads(plan_path.read_text(encoding="utf-8"))
            self.assertEqual(plan["execution_profile"], evidence.ASAN_EXECUTION_PROFILE)
            plan["prepare_options"]["execution_profile"] = (
                evidence.RELEASE_EXECUTION_PROFILE)
            plan_path.write_text(json.dumps(plan, indent=2), encoding="utf-8")
            refresh_native_final_manifest(self.root)

            report = evidence.analyze_capture(self.root, resource)

        control = report["capture_state"]["control_binding"]
        self.assertEqual(control["status"], "failed")
        self.assertIn(
            "capture plan execution profiles disagree",
            control["errors"])
        self.assertEqual(report["definition_of_done"]["overall_status"], "failed")

    def test_historical_schema_v2_without_profile_fields_remains_readable_unproven(
            self) -> None:
        historical_pin_sets = (
            evidence.PREVIOUS_SCHEMA_V2_CONTROLLER_SHA256,
            evidence.LEGACY_SCHEMA_V2_CONTROLLER_SHA256,
        )
        for historical_pins in historical_pin_sets:
            with self.subTest(launcher=historical_pins["launcher"]):
                if self.root.exists():
                    shutil.rmtree(self.root)
                self.root.mkdir()
                create_capture(self.root)
                resource = self.root.parent / (
                    f"resource-historical-{historical_pins['launcher'][:8]}.json")
                write_resource(resource)
                launcher_bytes = b"native-launcher-fixture".ljust(
                    evidence.EXPECTED_LAUNCHER_BYTE_COUNT, b"\0")
                launcher_sha = hashlib.sha256(launcher_bytes).hexdigest().upper()
                with mock.patch.dict(
                        evidence.EXPECTED_CONTROLLER_SHA256, {"launcher": launcher_sha}):
                    upgrade_capture_to_native_asan_v2(self.root, launcher_bytes)

                    plan_path = self.root / "capture-plan.json"
                    plan = json.loads(plan_path.read_text(encoding="utf-8"))
                    plan.pop("execution_profile")
                    plan["prepare_options"].pop("execution_profile")
                    plan["launcher_contract"].pop("execution_profile")
                    plan["expected_sha256"] = dict(historical_pins)
                    plan_path.write_text(json.dumps(plan, indent=2), encoding="utf-8")

                    state_path = self.root / "m6-controller-state.json"
                    state = json.loads(state_path.read_text(encoding="utf-8"))
                    state.pop("integrity_sha256", None)
                    state["expected_sha256"] = dict(historical_pins)
                    state["prepare_options"] = plan["prepare_options"]
                    state["bindings"]["launcher"] = historical_pins["launcher"]
                    state_path.write_text(json.dumps(state, indent=2), encoding="utf-8")

                    manifest_path = self.root / "audit" / "final-manifest.json"
                    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
                    manifest.pop("execution_profile")
                    manifest["expected_sha256"] = dict(historical_pins)
                    manifest_path.write_text(json.dumps(manifest, indent=2), encoding="utf-8")
                    refresh_native_final_manifest(self.root)

                    report = evidence.analyze_capture(self.root, resource)

                control = report["capture_state"]["control_binding"]
                self.assertEqual(control["status"], "passed")
                self.assertEqual(
                    control["controller_pin_revision"], "legacy_schema_v2_geometry")
                self.assertEqual(
                    report["capture_state"]["final_manifest_binding"]["status"], "passed")
                safety = self.criterion(
                    report, "no_crash_deadlock_use_after_free_or_unbounded_growth")
                native = safety["resource_evidence"]["observations"][
                    "native_asan_detector"]
                self.assertEqual(native["status"], "unproven")
                self.assertIn("historical schema-v2 launcher", native["reason"])
                self.assertEqual(
                    report["definition_of_done"]["overall_status"], "unproven")

    def test_current_asan_profile_closure_rejects_reproduced_tampering(self) -> None:
        cases = {
            "missing_plan_profile": "current profile-aware capture plan execution profiles",
            "missing_options_profile": "current profile-aware capture plan execution profiles",
            "wrong_contract_profile": "current ASan launcher contract execution profile",
            "release_contract_field": "current ASan launcher contract contains Release-only",
            "missing_final_profile": "current ASan final manifest does not carry",
            "wrong_final_profile": "current ASan final manifest does not carry",
            "release_final_field": "current ASan final manifest contains Release-only",
        }
        for case, expected_error in cases.items():
            with self.subTest(case=case):
                if self.root.exists():
                    shutil.rmtree(self.root)
                self.root.mkdir()
                create_capture(self.root)
                resource = self.root.parent / f"resource-profile-{case}.json"
                write_resource(resource)
                launcher_bytes = b"native-launcher-fixture".ljust(
                    evidence.EXPECTED_LAUNCHER_BYTE_COUNT, b"\0")
                launcher_sha = hashlib.sha256(launcher_bytes).hexdigest().upper()
                with mock.patch.dict(
                        evidence.EXPECTED_CONTROLLER_SHA256, {"launcher": launcher_sha}):
                    upgrade_capture_to_native_asan_v2(self.root, launcher_bytes)
                    plan_path = self.root / "capture-plan.json"
                    plan = json.loads(plan_path.read_text(encoding="utf-8"))
                    manifest_path = self.root / "audit" / "final-manifest.json"
                    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
                    if case == "missing_plan_profile":
                        plan.pop("execution_profile")
                    elif case == "missing_options_profile":
                        plan["prepare_options"].pop("execution_profile")
                    elif case == "wrong_contract_profile":
                        plan["launcher_contract"]["execution_profile"] = (
                            evidence.RELEASE_EXECUTION_PROFILE)
                    elif case == "release_contract_field":
                        plan["launcher_contract"]["memory_safety_contract"] = (
                            evidence.RELEASE_MEMORY_SAFETY_CONTRACT)
                    elif case == "missing_final_profile":
                        manifest.pop("execution_profile")
                    elif case == "wrong_final_profile":
                        manifest["execution_profile"] = evidence.RELEASE_EXECUTION_PROFILE
                    else:
                        manifest["detector_contract"] = evidence.RELEASE_DETECTOR_CONTRACT
                    plan_path.write_text(json.dumps(plan, indent=2), encoding="utf-8")
                    manifest_path.write_text(json.dumps(manifest, indent=2), encoding="utf-8")
                    refresh_native_final_manifest(self.root)

                    report = evidence.analyze_capture(self.root, resource)

                errors = (
                    report["capture_state"]["control_binding"]["errors"] +
                    report["capture_state"]["final_manifest_binding"]["errors"])
                self.assertTrue(
                    any(expected_error in error for error in errors),
                    f"missing expected error for {case}: {errors}")
                self.assertEqual(
                    report["definition_of_done"]["overall_status"], "failed")

    def test_schema_v2_empty_or_malformed_pin_maps_fail_structurally(self) -> None:
        bad_pin_maps = (("empty", {}), ("malformed", {"launcher": 7}))
        for profile in (evidence.ASAN_EXECUTION_PROFILE,
                        evidence.RELEASE_EXECUTION_PROFILE):
            for label, bad_pins in bad_pin_maps:
                with self.subTest(profile=profile, pins=label):
                    if self.root.exists():
                        shutil.rmtree(self.root)
                    self.root.mkdir()
                    create_capture(self.root)
                    resource = self.root.parent / f"resource-{profile}-{label}.json"
                    write_resource(resource)
                    launcher_bytes = (
                        (b"release-launcher-fixture" if
                         profile == evidence.RELEASE_EXECUTION_PROFILE else
                         b"native-launcher-fixture").ljust(
                            evidence.EXPECTED_LAUNCHER_BYTE_COUNT, b"\0"))
                    launcher_sha = hashlib.sha256(launcher_bytes).hexdigest().upper()
                    pins = (evidence.EXPECTED_RELEASE_CONTROLLER_SHA256
                            if profile == evidence.RELEASE_EXECUTION_PROFILE else
                            evidence.EXPECTED_CONTROLLER_SHA256)
                    with mock.patch.dict(pins, {"launcher": launcher_sha}):
                        if profile == evidence.RELEASE_EXECUTION_PROFILE:
                            upgrade_capture_to_release_v3(self.root, launcher_bytes)
                        else:
                            upgrade_capture_to_native_asan_v2(self.root, launcher_bytes)
                        plan_path = self.root / "capture-plan.json"
                        plan = json.loads(plan_path.read_text(encoding="utf-8"))
                        plan["expected_sha256"] = dict(bad_pins)
                        plan_path.write_text(json.dumps(plan, indent=2), encoding="utf-8")
                        if profile == evidence.RELEASE_EXECUTION_PROFILE:
                            refresh_release_final_manifest(self.root)
                        else:
                            refresh_native_final_manifest(self.root)

                        report = evidence.analyze_capture(self.root, resource)

                    control = report["capture_state"]["control_binding"]
                    self.assertEqual(control["status"], "failed")
                    self.assertIn(
                        "capture plan does not carry this validator's fixed M6 pins",
                        control["errors"])
                    self.assertEqual(
                        report["definition_of_done"]["overall_status"], "failed")

    def test_cli_accepts_explicit_external_safety_argument(self) -> None:
        parsed = evidence.build_parser().parse_args([
            "--artifact-root", str(self.root),
            "--external-safety-evidence", str(self.root / "external.json"),
            "--exit-reconciliation-evidence", str(self.root / "reconciliation.json"),
        ])
        self.assertEqual(parsed.external_safety_evidence, self.root / "external.json")
        self.assertEqual(
            parsed.exit_reconciliation_evidence, self.root / "reconciliation.json")

    def test_schema_v2_native_asan_chain_rejects_missing_or_tampered_evidence(self) -> None:
        launcher_bytes = b"native-launcher-fixture".ljust(
            evidence.EXPECTED_LAUNCHER_BYTE_COUNT, b"\0")
        launcher_sha = hashlib.sha256(launcher_bytes).hexdigest().upper()
        cases = (
            "missing", "empty", "arbitrary", "mismatch", "nonzero", "finding",
            "duplicate_init", "extra_prefix", "wrong_runtime_load", "wrong_image",
            "wrong_options", "launcher_mismatch", "marker_size", "marker_pid",
            "plan_detector_schema", "plan_geometry_contract",
            "successful_manifest_extra", "final_detector_contract",
        )
        for case in cases:
            with self.subTest(case=case), mock.patch.dict(
                    evidence.EXPECTED_CONTROLLER_SHA256, {"launcher": launcher_sha}):
                if self.root.exists():
                    shutil.rmtree(self.root)
                self.root.mkdir()
                create_capture(self.root)
                upgrade_capture_to_native_asan_v2(self.root, launcher_bytes)
                host_log = self.root / "host" / "detector" / "asan.1001"
                marker_path = self.root / "host" / "detector" / "process-exit.ini"
                marker = dict(
                    line.split("=", 1)
                    for line in marker_path.read_text(encoding="utf-8").splitlines())
                launch_path = self.root / "launch" / "launch-manifest.ini"
                launch = dict(
                    line.split("=", 1)
                    for line in launch_path.read_text(encoding="utf-8").splitlines())
                if case == "missing":
                    host_log.unlink()
                elif case == "empty":
                    host_log.write_bytes(b"")
                    marker["asan_log_size_bytes"] = "0"
                elif case == "arbitrary":
                    host_log.write_bytes(b"arbitrary text is not a detector initialization\n")
                    marker["asan_log_size_bytes"] = str(host_log.stat().st_size)
                    marker["asan_init_marker_count"] = "0"
                elif case == "mismatch":
                    marker["asan_log_path"] = str(
                        self.root / "client" / "detector" / "asan.1002")
                elif case == "nonzero":
                    marker["status"] = "nonzero_exit"
                    marker["exit_code"] = "5"
                else:
                    if case == "finding":
                        host_log.write_bytes(
                            b"AddressSanitizer Init done\n"
                            b"ERROR: AddressSanitizer: heap-use-after-free\n")
                        marker["asan_log_size_bytes"] = str(host_log.stat().st_size)
                        marker["asan_finding_marker_count"] = "1"
                    elif case == "duplicate_init":
                        host_log.write_bytes(
                            b"AddressSanitizer Init done\nAddressSanitizer Init done\n")
                        marker["asan_log_size_bytes"] = str(host_log.stat().st_size)
                        marker["asan_init_marker_count"] = "2"
                    elif case == "extra_prefix":
                        (host_log.parent / "asan.999").write_bytes(
                            b"AddressSanitizer Init done\n")
                    elif case == "wrong_runtime_load":
                        launch["host_asan_runtime_loaded"] = "0"
                    elif case == "wrong_image":
                        launch["host_process_image"] = r"C:\Games\Other.exe"
                    elif case == "wrong_options":
                        launch["host_asan_options"] += ":detect_leaks=1"
                    elif case == "launcher_mismatch":
                        staged = self.root / "launch" / "ror2_instance_launcher.exe"
                        contents = bytearray(staged.read_bytes())
                        contents[0] ^= 0xFF
                        staged.write_bytes(contents)
                    elif case == "marker_size":
                        marker["asan_log_size_bytes"] = str(host_log.stat().st_size + 1)
                    elif case == "marker_pid":
                        marker["pid"] = "999"
                    elif case == "successful_manifest_extra":
                        launch["geometry_retry_count"] = "1"
                if case != "missing":
                    write_ini(marker_path, marker)
                write_ini(launch_path, launch)
                if case == "plan_detector_schema":
                    plan_path = self.root / "capture-plan.json"
                    plan = json.loads(plan_path.read_text(encoding="utf-8"))
                    plan["launcher_contract"]["asan_detector"][
                        "launch_manifest_schema_version"] = 1
                    plan_path.write_text(json.dumps(plan, indent=2), encoding="utf-8")
                elif case == "plan_geometry_contract":
                    plan_path = self.root / "capture-plan.json"
                    plan = json.loads(plan_path.read_text(encoding="utf-8"))
                    plan["launcher_contract"]["final_window_verification"][
                        "shared_readiness_deadline_ms"] = 299999
                    plan_path.write_text(json.dumps(plan, indent=2), encoding="utf-8")
                elif case == "final_detector_contract":
                    manifest_path = self.root / "audit" / "final-manifest.json"
                    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
                    manifest["asan_detector_contract"]["launcher_attestation"][
                        "required_native_log_initialization_marker_count"] = 2
                    manifest_path.write_text(
                        json.dumps(manifest, indent=2), encoding="utf-8")
                refresh_native_final_manifest(self.root)
                resource = self.root.parent / "resource.json"
                write_resource(resource)

                report = evidence.analyze_capture(self.root, resource)

                safety = self.criterion(
                    report, "no_crash_deadlock_use_after_free_or_unbounded_growth")
                native = safety["resource_evidence"]["observations"][
                    "native_asan_detector"]
                self.assertEqual(native["status"], "failed")
                self.assertEqual(
                    safety["subclaims"]["use_after_free_detector"], "failed")
                self.assertEqual(safety["status"], "failed")
                self.assertEqual(report["definition_of_done"]["overall_status"], "failed")

    def test_schema_v2_failed_launch_manifest_has_bounded_diagnostic_pid_forms(self) -> None:
        launcher_bytes = b"native-launcher-fixture".ljust(
            evidence.EXPECTED_LAUNCHER_BYTE_COUNT, b"\0")
        launcher_sha = hashlib.sha256(launcher_bytes).hexdigest().upper()
        cases = ((0, 0, True), (1001, 1002, True), (1001, 0, False), (1001, 1001, False))
        for host_pid, client_pid, valid_pid_form in cases:
            with self.subTest(host_pid=host_pid, client_pid=client_pid), mock.patch.dict(
                    evidence.EXPECTED_CONTROLLER_SHA256, {"launcher": launcher_sha}):
                if self.root.exists():
                    shutil.rmtree(self.root)
                self.root.mkdir()
                create_capture(self.root)
                upgrade_capture_to_native_asan_v2(self.root, launcher_bytes)
                write_ini(self.root / "launch" / "launch-manifest.ini", {
                    "schema_version": 2,
                    "status": "failed",
                    "mode": "emulator_proxy_dual_direct",
                    "utc_unix_ms": 1784332800000,
                    "host_pid": host_pid,
                    "client_pid": client_pid,
                    "error": "final game window verification timed out",
                })
                refresh_native_final_manifest(self.root)

                report = evidence.analyze_capture(self.root)

                errors = report["capture_state"]["control_binding"]["errors"]
                self.assertIn("launcher manifest reports a failed launch", errors)
                self.assertNotIn("launcher manifest has an inexact field set", errors)
                pid_error = (
                    "failed launcher manifest PIDs are not both zero or distinct nonzero values")
                self.assertEqual(pid_error in errors, not valid_pid_form)

    def test_native_asan_without_a_selected_ten_cycle_window_stays_unproven(self) -> None:
        launcher_bytes = b"native-launcher-fixture".ljust(
            evidence.EXPECTED_LAUNCHER_BYTE_COUNT, b"\0")
        launcher_sha = hashlib.sha256(launcher_bytes).hexdigest().upper()
        with mock.patch.dict(
                evidence.EXPECTED_CONTROLLER_SHA256, {"launcher": launcher_sha}):
            create_capture(self.root, cycle_count=9)
            upgrade_capture_to_native_asan_v2(self.root, launcher_bytes)
            resource = self.root.parent / "resource.json"
            write_resource(resource)
            resource_document = json.loads(resource.read_text(encoding="utf-8"))
            resource_document["deadlock_watchdog"]["status"] = "unproven"
            resource.write_text(json.dumps(resource_document, indent=2), encoding="utf-8")
            report = evidence.analyze_capture(self.root, resource)

        safety = self.criterion(
            report, "no_crash_deadlock_use_after_free_or_unbounded_growth")
        native = safety["resource_evidence"]["observations"]["native_asan_detector"]
        self.assertEqual(native["status"], "unproven")
        self.assertFalse(native["full_selected_ten_cycle_interval"])
        self.assertEqual(safety["subclaims"]["use_after_free_detector"], "unproven")
        self.assertEqual(report["definition_of_done"]["overall_status"], "unproven")

    def test_native_asan_without_clean_emulator_closure_stays_unproven(self) -> None:
        launcher_bytes = b"native-launcher-fixture".ljust(
            evidence.EXPECTED_LAUNCHER_BYTE_COUNT, b"\0")
        launcher_sha = hashlib.sha256(launcher_bytes).hexdigest().upper()
        with mock.patch.dict(
                evidence.EXPECTED_CONTROLLER_SHA256, {"launcher": launcher_sha}):
            create_capture(self.root)
            upgrade_capture_to_native_asan_v2(self.root, launcher_bytes)
            lifecycle = self.root / "client" / "run" / "trace.jsonl"
            events = [event for event in read_jsonl(lifecycle)
                      if not (event.get("kind") == "meta" and
                              event.get("event") == "shutdown")]
            write_jsonl(lifecycle, events)
            refresh_native_final_manifest(self.root)
            resource = self.root.parent / "resource.json"
            write_resource(resource)
            report = evidence.analyze_capture(self.root, resource)

        safety = self.criterion(
            report, "no_crash_deadlock_use_after_free_or_unbounded_growth")
        native = safety["resource_evidence"]["observations"]["native_asan_detector"]
        self.assertEqual(native["status"], "unproven")
        self.assertEqual(native["normal_proxy_and_emulator_shutdown"], "unproven")
        self.assertEqual(safety["subclaims"]["use_after_free_detector"], "unproven")
        self.assertEqual(report["definition_of_done"]["overall_status"], "unproven")

    def test_fewer_cycles_and_absent_resource_evidence_stay_unproven(self) -> None:
        create_capture(self.root, cycle_count=9)
        (self.root / "ui").mkdir()
        (self.root / "ui" / "host-9999-claims-pass.png").write_bytes(b"not semantic")
        report = evidence.analyze_capture(self.root)
        self.assertEqual(report["definition_of_done"]["overall_status"], "unproven")
        self.assertEqual(
            self.criterion(report, "ten_consecutive_cycles_without_windows_restart")["status"],
            "unproven")
        self.assertEqual(
            self.criterion(report, "no_crash_deadlock_use_after_free_or_unbounded_growth")["status"],
            "unproven")
        self.assertFalse(report["selected_consecutive_cycles"])

    def test_trace_deadlock_claim_is_limited_to_selected_ten_cycle_interval(self) -> None:
        create_capture(self.root)
        report = evidence.analyze_capture(self.root)
        safety = self.criterion(
            report, "no_crash_deadlock_use_after_free_or_unbounded_growth")
        interval = safety["observed_deadlock_interval"]
        self.assertEqual(interval["status"], "passed")
        self.assertEqual(interval["scope"], "selected_ten_cycle_interval_only")
        self.assertEqual(interval["cycles"], list(range(1, 11)))
        self.assertEqual(
            safety["subclaims"]["no_deadlock_during_observed_ten_cycle_interval"],
            "passed")
        self.assertEqual(
            safety["subclaims"]["use_after_free_detector"], "unproven")
        self.assertEqual(safety["status"], "unproven")

    def test_missing_member_enumeration_is_not_inferred_from_join_or_png(self) -> None:
        create_capture(self.root, omit_client_roster_cycle=4)
        report = evidence.analyze_capture(self.root)
        cycle = report["cycles"][3]
        self.assertEqual(
            next(item for item in cycle["criteria"]
                 if item["criterion"] == "identical_two_member_rosters")["status"],
            "unproven")
        self.assertEqual(report["definition_of_done"]["overall_status"], "unproven")

    def test_inline_completion_is_explicit_failure_even_if_result_is_success(self) -> None:
        create_capture(self.root, inline_create_cycle=3)
        report = evidence.analyze_capture(self.root)
        callback = self.criterion(report, "callbacks_deferred_to_later_tick")
        self.assertEqual(callback["status"], "failed")
        self.assertEqual(report["definition_of_done"]["overall_status"], "failed")

    def test_inline_completion_outside_selected_window_still_fails(self) -> None:
        create_capture(self.root, cycle_count=11, inline_create_cycle=1)
        report = evidence.analyze_capture(self.root)
        self.assertEqual(report["selected_consecutive_cycles"], list(range(2, 12)))
        callback = self.criterion(report, "callbacks_deferred_to_later_tick")
        self.assertEqual(callback["status"], "failed")
        self.assertIn("completed before its API return", callback["reason"])

    def test_async_request_and_correlation_fields_must_bind_exactly(self) -> None:
        create_capture(self.root)
        host_path = self.root / "host" / "logs" / "proxy.jsonl"
        events = read_jsonl(host_path)
        callback = next(
            event for event in events
            if event["function"] == "EOS_Lobby_CreateLobby" and
            event["direction"] == "callback")
        callback["request_order"] = 999_999
        write_jsonl(host_path, events)

        report = evidence.analyze_capture(self.root)
        scheduling = self.criterion(report, "callbacks_deferred_to_later_tick")
        self.assertEqual(scheduling["status"], "failed")
        self.assertIn("correlation is incomplete", scheduling["reason"])
        self.assertEqual(report["evidence_integrity"]["status"], "failed")

        events = read_jsonl(host_path)
        callback = next(
            event for event in events
            if event["function"] == "EOS_Lobby_CreateLobby" and
            event["direction"] == "callback")
        callback["request_order"] = next(
            event["order"] for event in events
            if event["function"] == "EOS_Lobby_CreateLobby" and
            event["direction"] == "call")
        call = next(
            event for event in events
            if event["function"] == "EOS_Lobby_CreateLobby" and
            event["direction"] == "call")
        call["correlation_id"] = "m6-synthetic/host-role:999999"
        write_jsonl(host_path, events)
        report = evidence.analyze_capture(self.root)
        scheduling = self.criterion(report, "callbacks_deferred_to_later_tick")
        self.assertEqual(scheduling["status"], "failed")

    def test_physical_tick_write_inversion_uses_semantic_order(self) -> None:
        create_capture(self.root)
        host_path = self.root / "host" / "logs" / "proxy.jsonl"
        events = read_jsonl(host_path)
        callback = next(
            event for event in events
            if event["function"] == "EOS_Lobby_CreateLobby" and
            event["direction"] == "callback")
        tick_order = callback["tick_order"]
        tick_call_index = next(
            index for index, event in enumerate(events)
            if event["function"] == "EOS_Platform_Tick" and
            event["direction"] == "call" and event["order"] == tick_order)
        tick_return_index = next(
            index for index, event in enumerate(events)
            if event["function"] == "EOS_Platform_Tick" and
            event["direction"] == "return" and
            event["request_order"] == tick_order)
        callback_index = events.index(callback)
        self.assertEqual(
            [tick_call_index, callback_index, tick_return_index],
            list(range(tick_call_index, tick_call_index + 3)))
        events[tick_call_index:tick_return_index + 1] = [
            events[tick_return_index], callback, events[tick_call_index]]
        write_jsonl(host_path, events)

        report = evidence.analyze_capture(self.root)
        self.assertEqual(report["evidence_integrity"]["status"], "passed")
        self.assertEqual(report["selected_consecutive_cycles"], list(range(1, 11)))

    def test_update_lobby_is_retained_in_global_async_boundary_audit(self) -> None:
        create_capture(self.root, inline_update_after_cycles=True)
        report = evidence.analyze_capture(self.root)
        callback = self.criterion(report, "callbacks_deferred_to_later_tick")
        self.assertEqual(callback["status"], "failed")
        self.assertIn("EOS_Lobby_UpdateLobby", callback["reason"])

    def test_async_return_boundary_flags_are_authoritative(self) -> None:
        create_capture(self.root)
        host_path = self.root / "host" / "logs" / "proxy.jsonl"
        events = read_jsonl(host_path)
        returned = next(
            event for event in events
            if event["function"] == "EOS_Lobby_CreateLobby" and
            event["direction"] == "return")
        returned["safe"]["forwarded"] = False
        write_jsonl(host_path, events)

        report = evidence.analyze_capture(self.root)
        scheduling = self.criterion(report, "callbacks_deferred_to_later_tick")
        self.assertEqual(scheduling["status"], "failed")
        self.assertIn("forwarding failure", scheduling["reason"])

    def test_successful_update_can_change_friends_only_create_to_public(self) -> None:
        create_capture(self.root, create_friends_then_public=True)
        report = evidence.analyze_capture(self.root)
        for cycle in report["cycles"]:
            details = next(
                item for item in cycle["criteria"]
                if item["criterion"] == "discovered_lobby_details_match")
            self.assertEqual(details["status"], "passed")

    def test_contradictory_call_and_callback_lobby_tokens_fail(self) -> None:
        create_capture(self.root)
        client_path = self.root / "client" / "logs" / "proxy.jsonl"
        events = read_jsonl(client_path)
        join_call = next(
            event for event in events
            if event["function"] == "EOS_Lobby_JoinLobby" and
            event["direction"] == "call")
        join_call["safe"]["lobby_id"] = "lobby#ffffffffffffffff"
        write_jsonl(client_path, events)

        report = evidence.analyze_capture(self.root)
        join = next(
            item for item in report["cycles"][0]["criteria"]
            if item["criterion"] == "client_join_success")
        self.assertEqual(join["status"], "failed")
        self.assertIn("contradictory lobby tokens", join["reason"])
        self.assertEqual(report["selected_consecutive_cycles"], [])

    def test_join_must_follow_complete_find_copy_info_chain(self) -> None:
        create_capture(self.root)
        client_path = self.root / "client" / "logs" / "proxy.jsonl"
        events = read_jsonl(client_path)
        join_index = next(
            index for index, event in enumerate(events)
            if event["function"] == "EOS_Lobby_JoinLobby" and
            event["direction"] == "call")
        join_block = events[join_index:join_index + 5]
        del events[join_index:join_index + 5]
        info_index = next(
            index for index, event in enumerate(events)
            if event["function"] == "EOS_LobbyDetails_CopyInfo" and
            event["direction"] == "call")
        events[info_index:info_index] = join_block
        renumber_proxy_events(events)
        write_jsonl(client_path, events)

        report = evidence.analyze_capture(self.root)
        join = next(
            item for item in report["cycles"][0]["criteria"]
            if item["criterion"] == "client_join_success")
        self.assertEqual(join["status"], "unproven")
        self.assertEqual(report["selected_consecutive_cycles"], [])

    def test_sole_owner_leave_does_not_substitute_for_required_destroy(self) -> None:
        create_capture(self.root, owner_leave_terminal=True)
        report = evidence.analyze_capture(self.root)
        for cycle in report["cycles"]:
            terminal = next(item for item in cycle["criteria"]
                            if item["criterion"] == "host_destroy_success")
            self.assertEqual(terminal["status"], "unproven")
        self.assertEqual(report["selected_consecutive_cycles"], [])

    def test_sole_owner_leave_with_correlated_post_close_signal_is_terminal(self) -> None:
        create_capture(
            self.root, owner_leave_terminal=True, owner_leave_signal=True)
        report = evidence.analyze_capture(self.root)
        self.assertEqual(report["evidence_integrity"]["status"], "passed")
        self.assertEqual(report["selected_consecutive_cycles"], list(range(1, 11)))
        for cycle in report["cycles"]:
            terminal = next(item for item in cycle["criteria"]
                            if item["criterion"] == "host_destroy_success")
            self.assertEqual(terminal["status"], "passed")
            self.assertEqual(terminal["terminal_mode"], "EOS_Lobby_LeaveLobby")
            self.assertTrue(any(
                item.get("observation") == "post-close terminal removal"
                for item in terminal["evidence"]))

    def test_owner_leave_terminal_signal_is_fail_closed(self) -> None:
        lifecycle_path = self.root / "host" / "run" / "trace.jsonl"
        cases = {
            "wrong_correlation": ("unproven", "failed"),
            "duplicate_signal": ("failed", "failed"),
            "wrong_reason": ("unproven", "failed"),
            "wrong_order": ("failed", "passed"),
        }
        for case, (expected_status, expected_integrity) in cases.items():
            with self.subTest(case=case):
                if self.root.exists():
                    shutil.rmtree(self.root)
                self.root.mkdir()
                create_capture(
                    self.root, owner_leave_terminal=True, owner_leave_signal=True)
                events = read_jsonl(lifecycle_path)
                terminal_index = next(
                    index for index, event in enumerate(events)
                    if event.get("event") == "lobby_terminal")
                if case == "wrong_correlation":
                    events[terminal_index]["corr"] = "c#999"
                elif case == "duplicate_signal":
                    duplicate = dict(events[terminal_index])
                    duplicate["seq"] = events[-1]["seq"]
                    duplicate["t"] = events[-1]["t"]
                    events[-1]["seq"] += 1
                    events[-1]["t"] += 1
                    events.insert(-1, duplicate)
                elif case == "wrong_reason":
                    events[terminal_index]["reason"] = "migration_handoff"
                else:
                    return_index = next(
                        index for index, event in enumerate(events)
                        if event.get("kind") == "return" and
                        event.get("corr") == events[terminal_index]["corr"])
                    events[terminal_index]["seq"], events[return_index]["seq"] = (
                        events[return_index]["seq"], events[terminal_index]["seq"])
                    events[terminal_index]["t"], events[return_index]["t"] = (
                        events[return_index]["t"], events[terminal_index]["t"])
                write_jsonl(lifecycle_path, events)

                report = evidence.analyze_capture(self.root)
                terminal = next(item for item in report["cycles"][0]["criteria"]
                                if item["criterion"] == "host_destroy_success")
                self.assertEqual(terminal["status"], expected_status)
                self.assertEqual(report["selected_consecutive_cycles"], [])
                self.assertEqual(
                    report["evidence_integrity"]["status"], expected_integrity)

    def test_resource_bound_or_full_process_detector_failure_is_explicit_failure(self) -> None:
        create_capture(self.root)
        resource = self.root.parent / "resource.json"
        write_resource(resource, exceed=True)
        report = evidence.analyze_capture(self.root, resource)
        safety = self.criterion(
            report, "no_crash_deadlock_use_after_free_or_unbounded_growth")
        self.assertEqual(safety["status"], "failed")
        self.assertEqual(
            safety["subclaims"]["bounded_resource_samples"], "failed")

        write_resource(resource, uaf_status="failed")
        report = evidence.analyze_capture(self.root, resource)
        safety = self.criterion(
            report, "no_crash_deadlock_use_after_free_or_unbounded_growth")
        self.assertEqual(safety["status"], "failed")
        self.assertEqual(
            safety["subclaims"]["use_after_free_detector"], "failed")

    def test_resource_run_id_mismatch_fails_safety_and_integrity(self) -> None:
        create_capture(self.root)
        resource = self.root.parent / "resource.json"
        write_resource(resource)
        document = json.loads(resource.read_text(encoding="utf-8"))
        document["run_id"] = "wrong-run"
        resource.write_text(json.dumps(document, indent=2), encoding="utf-8")

        report = evidence.analyze_capture(self.root, resource)
        safety = self.criterion(
            report, "no_crash_deadlock_use_after_free_or_unbounded_growth")
        self.assertEqual(safety["status"], "failed")
        self.assertEqual(safety["subclaims"]["resource_evidence_integrity"], "failed")

    def test_resource_process_identity_is_required_for_pid_reuse_binding(self) -> None:
        create_capture(self.root)
        resource = self.root.parent / "resource.json"
        write_resource(resource)
        document = json.loads(resource.read_text(encoding="utf-8"))
        del document["roles"]["client"]["process_identity"]
        resource.write_text(json.dumps(document, indent=2), encoding="utf-8")

        report = evidence.analyze_capture(self.root, resource)
        safety = self.criterion(
            report, "no_crash_deadlock_use_after_free_or_unbounded_growth")
        self.assertEqual(safety["subclaims"]["resource_evidence_integrity"], "failed")
        self.assertEqual(safety["subclaims"]["bounded_resource_samples"], "failed")
        self.assertTrue(any(
            "resource role must contain exactly" in error
            for error in safety["resource_evidence"]["errors"]))

    def test_malformed_resource_roles_termination_and_dword_pid_fail_integrity(self) -> None:
        create_capture(self.root)
        resource = self.root.parent / "resource.json"

        write_resource(resource)
        document = json.loads(resource.read_text(encoding="utf-8"))
        del document["roles"]["client"]
        resource.write_text(json.dumps(document, indent=2), encoding="utf-8")
        report = evidence.analyze_capture(self.root, resource)
        safety = self.criterion(
            report, "no_crash_deadlock_use_after_free_or_unbounded_growth")
        self.assertEqual(safety["subclaims"]["resource_evidence_integrity"], "failed")

        write_resource(resource)
        document = json.loads(resource.read_text(encoding="utf-8"))
        document["roles"]["spectator"] = document["roles"]["client"]
        resource.write_text(json.dumps(document, indent=2), encoding="utf-8")
        report = evidence.analyze_capture(self.root, resource)
        safety = self.criterion(
            report, "no_crash_deadlock_use_after_free_or_unbounded_growth")
        self.assertEqual(safety["subclaims"]["resource_evidence_integrity"], "failed")
        self.assertTrue(any(
            "exactly host and client" in error
            for error in safety["resource_evidence"]["errors"]))

        write_resource(resource)
        document = json.loads(resource.read_text(encoding="utf-8"))
        document["roles"]["host"]["termination"] = {
            "observed": False,
            "exit_code": 0,
            "forced": False,
        }
        resource.write_text(json.dumps(document, indent=2), encoding="utf-8")
        report = evidence.analyze_capture(self.root, resource)
        safety = self.criterion(
            report, "no_crash_deadlock_use_after_free_or_unbounded_growth")
        self.assertEqual(safety["subclaims"]["resource_evidence_integrity"], "failed")
        self.assertTrue(any(
            "termination record is malformed" in error
            for error in safety["resource_evidence"]["errors"]))

        write_resource(resource)
        document = json.loads(resource.read_text(encoding="utf-8"))
        document["roles"]["client"]["pid"] = 1002 + (1 << 32)
        resource.write_text(json.dumps(document, indent=2), encoding="utf-8")
        checked = evidence._resource_check(
            resource, RUN_ID, {"host": None, "client": None}, None)
        self.assertEqual(checked["status"], "failed")
        self.assertTrue(any("DWORD range" in error for error in checked["errors"]))
        report = evidence.analyze_capture(self.root, resource)
        self.assertEqual(report["evidence_integrity"]["status"], "failed")

    def test_resource_samples_must_be_temporally_bound_and_exactly_paired(self) -> None:
        create_capture(self.root)
        resource = self.root.parent / "resource.json"
        write_resource(resource)
        document = json.loads(resource.read_text(encoding="utf-8"))
        for role in ("host", "client"):
            for sample in document["roles"][role]["samples"]:
                sample["time_utc"] = "2026-07-18T00:00:00Z"
        resource.write_text(json.dumps(document, indent=2), encoding="utf-8")

        report = evidence.analyze_capture(self.root, resource)
        safety = self.criterion(
            report, "no_crash_deadlock_use_after_free_or_unbounded_growth")
        self.assertEqual(safety["subclaims"]["bounded_resource_samples"], "failed")

        write_resource(resource)
        document = json.loads(resource.read_text(encoding="utf-8"))
        document["roles"]["client"]["samples"][5]["time_utc"] = \
            "2026-07-18T00:00:52.000001Z"
        resource.write_text(json.dumps(document, indent=2), encoding="utf-8")
        report = evidence.analyze_capture(self.root, resource)
        safety = self.criterion(
            report, "no_crash_deadlock_use_after_free_or_unbounded_growth")
        self.assertEqual(safety["subclaims"]["bounded_resource_samples"], "failed")

    def test_resource_rejects_extra_cycles_and_boolean_exit_watchdog_values(self) -> None:
        create_capture(self.root)
        resource = self.root.parent / "resource.json"
        write_resource(resource)
        document = json.loads(resource.read_text(encoding="utf-8"))
        extra = dict(document["roles"]["host"]["samples"][-1])
        extra.update({
            "cycle": 11, "phase": "after-cycle-11",
            "time_utc": "2026-07-18T00:01:52Z",
            "private_bytes": 999_999_999,
        })
        document["roles"]["host"]["samples"].append(extra)
        document["roles"]["host"]["termination"]["exit_code"] = False
        document["deadlock_watchdog"]["timeout_seconds"] = True
        resource.write_text(json.dumps(document, indent=2), encoding="utf-8")

        report = evidence.analyze_capture(self.root, resource)
        safety = self.criterion(
            report, "no_crash_deadlock_use_after_free_or_unbounded_growth")
        self.assertEqual(safety["subclaims"]["bounded_resource_samples"], "failed")
        self.assertEqual(safety["subclaims"]["clean_process_termination"], "failed")
        self.assertEqual(
            safety["resource_evidence"]["subclaims"]["deadlock_watchdog"],
            "failed")

    def test_details_mismatch_and_invalid_notification_registration_are_failures(self) -> None:
        create_capture(self.root)
        client_path = self.root / "client" / "logs" / "proxy.jsonl"
        events = read_jsonl(client_path)
        attribute = next(event for event in events
                         if event["function"] == "EOS_LobbyDetails_CopyAttributeByIndex" and
                         event["direction"] == "return")
        attribute["safe"]["attribute"]["value_hmac"] = "attr#ffffffffffffffffffffffffffffffff"
        notification = next(event for event in events
                            if event["direction"] == "notification")
        notification["request_order"] = 999999
        write_jsonl(client_path, events)

        report = evidence.analyze_capture(self.root)
        first = report["cycles"][0]
        details_result = next(item for item in first["criteria"]
                              if item["criterion"] == "discovered_lobby_details_match")
        notification_result = next(
            item for item in first["criteria"]
            if item["criterion"] == "appropriate_lobby_member_notifications")
        self.assertEqual(details_result["status"], "failed")
        self.assertEqual(notification_result["status"], "unproven")
        self.assertEqual(report["evidence_integrity"]["status"], "failed")

    def test_later_complete_discovery_beats_first_partial_candidate(self) -> None:
        create_capture(self.root)
        client_path = self.root / "client" / "logs" / "proxy.jsonl"
        events = read_jsonl(client_path)
        base = TRACE_EPOCH_US + 10_000_000
        partial_search = "search#f000000000000001"
        partial_handle = details("client", 1, 2)
        partial = ProxyBuilder("client-role", 1002)
        partial.async_success(
            "EOS_LobbySearch_Find", time_us=base + 5,
            local_user=CLIENT_PUID,
            call_safe={"search_handle": partial_search}, callback_safe={})
        partial.sync_return(
            "EOS_LobbySearch_GetSearchResultCount", time_us=base + 10,
            safe={"search_handle": partial_search, "count": 1}, result=None)
        partial.sync_return(
            "EOS_LobbySearch_CopySearchResultByIndex", time_us=base + 12,
            safe={"search_handle": partial_search, "search_index": 0,
                  "details_handle": partial_handle, "lobby_id": lobby(1)})
        partial.sync_return(
            "EOS_LobbyDetails_CopyInfo", time_us=base + 14,
            safe={"search_handle": partial_search, "search_index": 0,
                  "details_handle": partial_handle, "lobby_id": lobby(1),
                  "owner_user": HOST_PUID, "permission": 0,
                  "available_slots": 3, "max_members": 4,
                  "allow_invites": True})
        partial.sync_return(
            "EOS_LobbyDetails_CopyAttributeByKey", time_us=base + 16,
            safe={"search_handle": partial_search, "search_index": 0,
                  "details_handle": partial_handle, "lobby_id": lobby(1),
                  "attribute": safe_attribute(1), "visibility": 0})
        insert_at = next(
            offset for offset, event in enumerate(events)
            if event["function"] == "EOS_LobbySearch_Find" and
            event["direction"] == "call")
        splice_proxy_events(events, insert_at, partial.events)
        write_jsonl(client_path, events)

        report = evidence.analyze_capture(self.root)
        cycle = report["cycles"][0]
        discovery = next(item for item in cycle["criteria"]
                         if item["criterion"] == "client_find_discovery")
        details_result = next(item for item in cycle["criteria"]
                              if item["criterion"] ==
                              "discovered_lobby_details_match")
        self.assertEqual(discovery["candidate_count"], 2)
        self.assertTrue(discovery["selected_discovery_complete"])
        self.assertEqual(discovery["selected_details_handle"], details("client", 1, 1))
        self.assertEqual(details_result["status"], "passed")

    def test_complete_candidates_in_one_revision_must_not_disagree(self) -> None:
        create_capture(self.root)
        client_path = self.root / "client" / "logs" / "proxy.jsonl"
        events = read_jsonl(client_path)
        base = TRACE_EPOCH_US + 10_000_000
        conflicting_search = "search#e000000000000001"
        conflicting_handle = details("client", 1, 2)
        conflicting = ProxyBuilder("client-role", 1002)
        conflicting.async_success(
            "EOS_LobbySearch_Find", time_us=base + 5,
            local_user=CLIENT_PUID,
            call_safe={"search_handle": conflicting_search}, callback_safe={})
        conflicting.sync_return(
            "EOS_LobbySearch_GetSearchResultCount", time_us=base + 10,
            safe={"search_handle": conflicting_search, "count": 1}, result=None)
        conflicting.sync_return(
            "EOS_LobbySearch_CopySearchResultByIndex", time_us=base + 12,
            safe={"search_handle": conflicting_search, "search_index": 0,
                  "details_handle": conflicting_handle, "lobby_id": lobby(1)})
        conflicting.sync_return(
            "EOS_LobbyDetails_CopyInfo", time_us=base + 14,
            safe={"search_handle": conflicting_search, "search_index": 0,
                  "details_handle": conflicting_handle, "lobby_id": lobby(1),
                  "owner_user": HOST_PUID, "permission": 0,
                  "available_slots": 3, "max_members": 4,
                  "allow_invites": True})
        conflicting.sync_return(
            "EOS_LobbyDetails_GetAttributeCount", time_us=base + 16,
            safe={"search_handle": conflicting_search, "search_index": 0,
                  "details_handle": conflicting_handle, "lobby_id": lobby(1),
                  "count": 1}, result=None)
        conflicting.sync_return(
            "EOS_LobbyDetails_CopyAttributeByIndex", time_us=base + 18,
            safe={"search_handle": conflicting_search, "search_index": 0,
                  "details_handle": conflicting_handle, "lobby_id": lobby(1),
                  "index": 0, "attribute": safe_attribute(999),
                  "visibility": 0})
        insert_at = next(
            offset for offset, event in enumerate(events)
            if event["function"] == "EOS_LobbySearch_Find" and
            event["direction"] == "call")
        splice_proxy_events(events, insert_at, conflicting.events)
        write_jsonl(client_path, events)

        report = evidence.analyze_capture(self.root)
        cycle = report["cycles"][0]
        discovery = next(item for item in cycle["criteria"]
                         if item["criterion"] == "client_find_discovery")
        details_result = next(item for item in cycle["criteria"]
                              if item["criterion"] ==
                              "discovered_lobby_details_match")
        self.assertEqual(discovery["selected_details_handle"], details("client", 1, 1))
        self.assertEqual(discovery["conflicting_complete_candidate_revisions"], [0])
        self.assertEqual(details_result["status"], "failed")
        self.assertTrue(details_result["cross_candidate_enumeration_conflict"])

    def test_incomplete_index_enumeration_is_unproven_not_failed(self) -> None:
        create_capture(self.root)
        client_path = self.root / "client" / "logs" / "proxy.jsonl"
        events = read_jsonl(client_path)
        count = next(
            event for event in events
            if event["function"] == "EOS_LobbyDetails_GetAttributeCount" and
            event["direction"] == "return" and
            event["safe"].get("lobby_id") == lobby(1))
        count["safe"]["count"] = 2
        write_jsonl(client_path, events)

        report = evidence.analyze_capture(self.root)
        cycle = report["cycles"][0]
        discovery = next(item for item in cycle["criteria"]
                         if item["criterion"] == "client_find_discovery")
        details_result = next(item for item in cycle["criteria"]
                              if item["criterion"] ==
                              "discovered_lobby_details_match")
        self.assertFalse(discovery["selected_discovery_complete"])
        self.assertEqual(details_result["status"], "unproven")
        self.assertFalse(details_result["client_enumeration_complete"])

    def test_host_attribute_snapshots_are_matched_within_update_revision(self) -> None:
        create_capture(self.root)
        host_path = self.root / "host" / "logs" / "proxy.jsonl"
        host_events = read_jsonl(host_path)
        base = TRACE_EPOCH_US + 10_000_000
        injected = ProxyBuilder("host-role", 1001)

        def add_revision(time_us: int, suffix: int, attribute_index: int,
                         *, bind_before_update: bool = False) -> None:
            handle = details("host", 1, suffix)
            if bind_before_update:
                injected.sync_return(
                    "EOS_Lobby_CopyLobbyDetailsHandle", time_us=time_us - 5,
                    local_user=HOST_PUID,
                    safe={"details_handle": handle, "lobby_id": lobby(1)})
                injected.sync_return(
                    "EOS_LobbyDetails_CopyInfo", time_us=time_us - 3,
                    safe={"details_handle": handle, "lobby_id": lobby(1),
                          "owner_user": HOST_PUID, "permission": 0,
                          "available_slots": 3, "max_members": 4,
                          "allow_invites": True})
            injected.async_success(
                "EOS_Lobby_UpdateLobby", time_us=time_us,
                local_user=None, call_safe={}, callback_safe={"lobby_id": lobby(1)})
            if bind_before_update:
                scalar_handle = details("host", 1, suffix + 10)
                injected.sync_return(
                    "EOS_Lobby_CopyLobbyDetailsHandle", time_us=time_us + 4,
                    local_user=HOST_PUID,
                    safe={"details_handle": scalar_handle, "lobby_id": lobby(1)})
                injected.sync_return(
                    "EOS_LobbyDetails_CopyInfo", time_us=time_us + 5,
                    safe={"details_handle": scalar_handle, "lobby_id": lobby(1),
                          "owner_user": HOST_PUID, "permission": 0,
                          "available_slots": 3, "max_members": 4,
                          "allow_invites": True})
                count_offset = 7
            else:
                injected.sync_return(
                    "EOS_Lobby_CopyLobbyDetailsHandle", time_us=time_us + 5,
                    local_user=HOST_PUID,
                    safe={"details_handle": handle, "lobby_id": lobby(1)})
                injected.sync_return(
                    "EOS_LobbyDetails_CopyInfo", time_us=time_us + 7,
                    safe={"details_handle": handle, "lobby_id": lobby(1),
                          "owner_user": HOST_PUID, "permission": 0,
                          "available_slots": 3, "max_members": 4,
                          "allow_invites": True})
                count_offset = 9
            injected.sync_return(
                "EOS_LobbyDetails_GetAttributeCount", time_us=time_us + count_offset,
                safe={"details_handle": handle, "lobby_id": lobby(1),
                      "count": 1}, result=None)
            injected.sync_return(
                "EOS_LobbyDetails_CopyAttributeByIndex",
                time_us=time_us + count_offset + 2,
                safe={"details_handle": handle, "lobby_id": lobby(1), "index": 0,
                      "attribute": safe_attribute(attribute_index), "visibility": 0})

        add_revision(base + 20, 2, 101, bind_before_update=True)
        add_revision(base + 36, 3, 201)
        notification_index = next(
            offset for offset, event in enumerate(host_events)
            if event["direction"] == "notification" and
            event["safe"].get("lobby_id") == lobby(1))
        splice_proxy_events(host_events, notification_index - 1, injected.events)
        write_jsonl(host_path, host_events)

        client_path = self.root / "client" / "logs" / "proxy.jsonl"
        client_events = read_jsonl(client_path)
        for event in client_events:
            if (event["direction"] == "return" and
                    event["function"] in {
                        "EOS_LobbyDetails_CopyAttributeByIndex",
                        "EOS_LobbyDetails_CopyAttributeByKey"} and
                    event["safe"].get("lobby_id") == lobby(1)):
                event["safe"]["attribute"] = safe_attribute(101)
        write_jsonl(client_path, client_events)

        report = evidence.analyze_capture(self.root)
        details_result = next(
            item for item in report["cycles"][0]["criteria"]
            if item["criterion"] == "discovered_lobby_details_match")
        self.assertEqual(details_result["status"], "passed")
        self.assertEqual(details_result["revision_boundary"], 1)
        self.assertEqual(details_result["attribute_count"], 1)

    def test_host_create_and_later_coherent_snapshot_prove_details(self) -> None:
        create_capture(self.root)
        client_events = read_jsonl(
            self.root / "client" / "logs" / "proxy.jsonl")
        client_info_time = next(
            event["time_us"] for event in client_events
            if event["function"] == "EOS_LobbyDetails_CopyInfo" and
            event["direction"] == "return" and
            event["safe"].get("lobby_id") == lobby(1))

        host_path = self.root / "host" / "logs" / "proxy.jsonl"
        host_events = read_jsonl(host_path)
        host_handle = details("host", 1, 1)
        offsets = {
            "EOS_LobbyDetails_CopyInfo": 1,
            "EOS_LobbyDetails_GetAttributeCount": 2,
            "EOS_LobbyDetails_CopyAttributeByIndex": 3,
            "EOS_LobbyDetails_CopyAttributeByKey": 4,
        }
        for event in host_events:
            if (event["direction"] == "return" and
                    event["safe"].get("details_handle") == host_handle and
                    event["function"] in offsets):
                event["time_us"] = client_info_time + offsets[event["function"]]
        write_jsonl(host_path, host_events)

        report = evidence.analyze_capture(self.root)
        details_result = next(
            item for item in report["cycles"][0]["criteria"]
            if item["criterion"] == "discovered_lobby_details_match")
        observations = [item["observation"] for item in details_result["evidence"]]
        self.assertEqual(details_result["status"], "passed")
        self.assertIn("host lobby create request", observations)
        self.assertNotIn("host lobby info", observations)

    def test_discovery_copy_info_must_bind_search_handle_and_index(self) -> None:
        create_capture(self.root)
        client_path = self.root / "client" / "logs" / "proxy.jsonl"
        events = read_jsonl(client_path)
        info = next(
            event for event in events
            if event["function"] == "EOS_LobbyDetails_CopyInfo" and
            event["direction"] == "return")
        copied = next(
            event for event in events
            if event["function"] == "EOS_LobbySearch_CopySearchResultByIndex" and
            event["direction"] == "return")
        info["safe"]["search_index"] = 7
        copied["safe"]["search_index"] = 7
        write_jsonl(client_path, events)

        report = evidence.analyze_capture(self.root)
        discovery = next(
            item for item in report["cycles"][0]["criteria"]
            if item["criterion"] == "client_find_discovery")
        self.assertEqual(discovery["status"], "unproven")

    def test_reused_search_handle_keeps_each_find_generation(self) -> None:
        create_capture(self.root)
        client_path = self.root / "client" / "logs" / "proxy.jsonl"
        events = read_jsonl(client_path)
        reused = "search#0000000000000001"
        for event in events:
            if "search_handle" in event["safe"]:
                event["safe"]["search_handle"] = reused
        write_jsonl(client_path, events)

        report = evidence.analyze_capture(self.root)
        self.assertEqual(report["selected_consecutive_cycles"], list(range(1, 11)))

    def test_zero_notification_id_is_invalid(self) -> None:
        create_capture(self.root)
        for role in ("host", "client"):
            path = self.root / role / "logs" / "proxy.jsonl"
            events = read_jsonl(path)
            registration = next(
                event for event in events
                if event["function"] == "EOS_Lobby_AddNotifyLobbyUpdateReceived" and
                event["direction"] == "return")
            registration["safe"]["notification_id"] = 0
            write_jsonl(path, events)

        report = evidence.analyze_capture(self.root)
        criterion = next(
            item for item in report["cycles"][0]["criteria"]
            if item["criterion"] == "appropriate_lobby_member_notifications")
        self.assertEqual(criterion["status"], "failed")

    def test_notification_registration_return_must_bind_its_call(self) -> None:
        create_capture(self.root)
        host_path = self.root / "host" / "logs" / "proxy.jsonl"
        events = read_jsonl(host_path)
        registration = next(
            event for event in events
            if event["function"] == "EOS_Lobby_AddNotifyLobbyUpdateReceived" and
            event["direction"] == "return")
        registration["request_order"] = 999_999
        write_jsonl(host_path, events)

        report = evidence.analyze_capture(self.root)
        criterion = next(
            item for item in report["cycles"][0]["criteria"]
            if item["criterion"] == "appropriate_lobby_member_notifications")
        self.assertEqual(criterion["status"], "failed")
        self.assertEqual(report["evidence_integrity"]["status"], "failed")

    def test_impossible_fresh_lobby_slots_fail_even_when_roles_agree(self) -> None:
        create_capture(self.root)
        for role in ("host", "client"):
            path = self.root / role / "logs" / "proxy.jsonl"
            events = read_jsonl(path)
            info = next(event for event in events
                        if event["function"] == "EOS_LobbyDetails_CopyInfo" and
                        event["direction"] == "return")
            info["safe"]["available_slots"] = 0
            write_jsonl(path, events)

        report = evidence.analyze_capture(self.root)
        criterion = next(
            item for item in report["cycles"][0]["criteria"]
            if item["criterion"] == "discovered_lobby_details_match")
        self.assertEqual(criterion["status"], "failed")
        self.assertIn("available_slots", criterion["scalar_mismatches"])

    def test_member_attribute_update_alone_does_not_prove_join_or_leave(self) -> None:
        create_capture(self.root)
        for role in ("host", "client"):
            path = self.root / role / "logs" / "proxy.jsonl"
            events = read_jsonl(path)
            for event in events:
                if event["function"] == "EOS_Lobby_AddNotifyLobbyUpdateReceived":
                    event["function"] = "EOS_Lobby_AddNotifyLobbyMemberUpdateReceived"
            write_jsonl(path, events)

        report = evidence.analyze_capture(self.root)
        criterion = next(
            item for item in report["cycles"][0]["criteria"]
            if item["criterion"] == "appropriate_lobby_member_notifications")
        self.assertEqual(criterion["status"], "unproven")

    def test_roster_members_outside_snapshot_time_window_are_not_accepted(self) -> None:
        create_capture(self.root)
        client_path = self.root / "client" / "logs" / "proxy.jsonl"
        events = read_jsonl(client_path)
        for event in events:
            if (event["function"] == "EOS_LobbyDetails_GetMemberByIndex" and
                    event["direction"] == "return" and
                    event["safe"].get("lobby_id") == lobby(1)):
                event["time_us"] = 999_999_999
        write_jsonl(client_path, events)

        report = evidence.analyze_capture(self.root)
        criterion = next(
            item for item in report["cycles"][0]["criteria"]
            if item["criterion"] == "identical_two_member_rosters")
        self.assertEqual(criterion["status"], "unproven")

    def test_null_local_user_on_any_relevant_call_fails_identity(self) -> None:
        create_capture(self.root)
        client_path = self.root / "client" / "logs" / "proxy.jsonl"
        events = read_jsonl(client_path)
        relevant = {
            "EOS_LobbySearch_Find", "EOS_Lobby_JoinLobby",
            "EOS_Lobby_JoinLobbyById", "EOS_Lobby_LeaveLobby",
        }
        changed = 0
        for event in events:
            if (event["direction"] == "call" and event["function"] in relevant and
                    changed > 0):
                event["local_user"] = None
            if event["direction"] == "call" and event["function"] in relevant:
                changed += 1
        write_jsonl(client_path, events)

        report = evidence.analyze_capture(self.root)
        identity = self.criterion(report, "client_distinct_product_user_id")
        self.assertEqual(identity["status"], "failed")
        self.assertGreater(identity["missing_local_user_call_count"], 0)

    def test_malformed_jsonl_fails_integrity_and_require_pass_cli(self) -> None:
        create_capture(self.root)
        proxy = self.root / "host" / "logs" / "proxy.jsonl"
        proxy.write_bytes(proxy.read_bytes() + b"{not-json}\n")
        report = evidence.analyze_capture(self.root)
        self.assertEqual(report["evidence_integrity"]["status"], "failed")
        self.assertEqual(report["definition_of_done"]["overall_status"], "failed")

        completed = subprocess.run(
            [sys.executable, str(TOOL_PATH), "--artifact-root", str(self.root),
             "--require-pass"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, check=False)
        self.assertEqual(completed.returncode, 1)
        rendered = json.loads(completed.stdout)
        self.assertEqual(rendered["evidence_integrity"]["status"], "failed")

    def test_malformed_shutdown_binding_and_explicit_crash_marker_fail(self) -> None:
        create_capture(self.root)
        host_path = self.root / "host" / "logs" / "proxy.jsonl"
        events = read_jsonl(host_path)
        shutdown = next(
            event for event in events
            if event["function"] == "EOS_Shutdown" and event["direction"] == "return")
        shutdown["request_order"] = 999_999
        write_jsonl(host_path, events)
        (self.root / "host" / "logs" / "unity.log").write_text(
            "Crash!!!\n", encoding="utf-8")

        report = evidence.analyze_capture(self.root)
        safety = self.criterion(
            report, "no_crash_deadlock_use_after_free_or_unbounded_growth")
        self.assertEqual(safety["subclaims"]["normal_proxy_and_emulator_shutdown"], "failed")
        self.assertEqual(safety["subclaims"]["no_explicit_crash_signal"], "failed")
        self.assertIn("Crash!!!", safety["explicit_crash_markers"])

    def test_capture_control_role_mismatch_is_an_integrity_failure(self) -> None:
        create_capture(self.root)
        plan_path = self.root / "capture-plan.json"
        plan = json.loads(plan_path.read_text(encoding="utf-8"))
        plan["prepare_options"]["client_instance"] = "wrong-client-role"
        plan_path.write_text(json.dumps(plan, indent=2), encoding="utf-8")

        report = evidence.analyze_capture(self.root)
        binding = report["capture_state"]["control_binding"]
        self.assertEqual(binding["status"], "failed")
        self.assertEqual(report["evidence_integrity"]["status"], "failed")
        self.assertEqual(report["definition_of_done"]["overall_status"], "failed")

    def test_rotated_lifecycle_segments_are_read_oldest_to_live_and_bound(self) -> None:
        create_capture(self.root)
        host_live = self.root / "host" / "run" / "trace.jsonl"
        events = read_jsonl(host_live)
        write_jsonl(host_live.with_name("trace.1.jsonl"), events[:2])
        rotate = {
            "v": 1, "seq": 3, "t": 4, "pid": 1001, "inst": "host-role",
            "tid": "t#0", "kind": "meta", "event": "rotate",
        }
        # Authentic rotation emits the fresh-file N+1 rotate record before the
        # triggering record that already owns N.
        write_jsonl(host_live, [rotate, events[2]])
        finalize_capture(self.root)

        report = evidence.analyze_capture(self.root)
        self.assertEqual(report["evidence_integrity"]["status"], "passed")
        self.assertEqual(
            report["capture_state"]["final_manifest_binding"]["status"],
            "passed")
        self.assertEqual(
            report["input_files"]["host_lifecycle_trace_1_jsonl"]["relative_path"],
            "host/run/trace.1.jsonl")
        self.assertEqual(
            self.criterion(report, "host_stable_valid_product_user_id")["status"],
            "passed")

    def test_extra_lifecycle_pid_cannot_bypass_exact_role_binding(self) -> None:
        create_capture(self.root)
        host_path = self.root / "host" / "run" / "trace.jsonl"
        events = read_jsonl(host_path)
        events.append({
            "v": 1, "seq": 3, "t": 4, "pid": 9999, "inst": "host-role",
            "tid": "t#0", "kind": "meta", "event": "profile",
        })
        write_jsonl(host_path, events)

        report = evidence.analyze_capture(self.root)
        self.assertEqual(report["evidence_integrity"]["status"], "failed")
        self.assertIn(
            "host proxy and lifecycle PIDs differ",
            report["evidence_integrity"]["errors"])

    def test_malformed_controller_field_types_fail_without_type_errors(self) -> None:
        create_capture(self.root)
        plan_path = self.root / "capture-plan.json"
        plan = json.loads(plan_path.read_text(encoding="utf-8"))
        plan["prepare_options"]["run_label"] = []
        plan_path.write_text(json.dumps(plan, indent=2), encoding="utf-8")
        state_path = self.root / "m6-controller-state.json"
        state = json.loads(state_path.read_text(encoding="utf-8"))
        state["status"] = []
        state.pop("integrity_sha256")
        state["integrity_sha256"] = hashlib.sha256(json.dumps(
            state, sort_keys=True, separators=(",", ":"), ensure_ascii=False
        ).encode("utf-8")).hexdigest().upper()
        state_path.write_text(json.dumps(state, indent=2), encoding="utf-8")

        report = evidence.analyze_capture(self.root)
        self.assertEqual(report["capture_state"]["control_binding"]["status"], "failed")
        self.assertEqual(report["evidence_integrity"]["status"], "failed")

    def test_finalized_manifest_binds_every_semantic_input(self) -> None:
        create_capture(self.root)
        finalize_capture(self.root)

        report = evidence.analyze_capture(self.root)
        binding = report["capture_state"]["final_manifest_binding"]
        self.assertEqual(binding["status"], "passed")
        self.assertEqual(binding["errors"], [])
        self.assertEqual(report["evidence_integrity"]["status"], "passed")

    def test_finalized_manifest_missing_or_malformed_fails_without_traceback(self) -> None:
        create_capture(self.root)
        manifest_path = finalize_capture(self.root)
        manifest_path.unlink()
        report = evidence.analyze_capture(self.root)
        binding = report["capture_state"]["final_manifest_binding"]
        self.assertEqual(binding["status"], "failed")
        self.assertIn("final manifest is missing", binding["errors"][0])

        manifest_path = finalize_capture(self.root)
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        manifest["artifacts"] = 1
        manifest_path.write_text(json.dumps(manifest, indent=2), encoding="utf-8")
        _rewrite_state_integrity(
            self.root,
            status="finalized",
            final_manifest_sha256=hashlib.sha256(
                manifest_path.read_bytes()).hexdigest().upper())
        report = evidence.analyze_capture(self.root)
        binding = report["capture_state"]["final_manifest_binding"]
        self.assertEqual(binding["status"], "failed")
        self.assertIn("final manifest artifacts must be an array", binding["errors"])
        self.assertEqual(report["evidence_integrity"]["status"], "failed")

    def test_missing_capture_plan_returns_structured_unproven_binding(self) -> None:
        create_capture(self.root)
        (self.root / "capture-plan.json").unlink()

        report = evidence.analyze_capture(self.root)
        binding = report["capture_state"]["control_binding"]
        self.assertEqual(binding["status"], "unproven")
        self.assertIn("capture-plan.json", binding["missing"])
        self.assertEqual(
            report["capture_state"]["final_manifest_binding"]["status"],
            "unproven")

    def test_malformed_proxy_integer_fields_fail_closed_without_traceback(self) -> None:
        create_capture(self.root)
        host_path = self.root / "host" / "logs" / "proxy.jsonl"
        events = read_jsonl(host_path)
        tick_return = next(
            event for event in events
            if event["function"] == "EOS_Platform_Tick" and
            event["direction"] == "return")
        tick_return["request_order"] = []
        write_jsonl(host_path, events)

        report = evidence.analyze_capture(self.root)
        self.assertEqual(report["evidence_integrity"]["status"], "failed")
        self.assertTrue(any(
            "request_order" in error
            for error in report["evidence_integrity"]["errors"]))

    def test_pathological_json_values_become_structured_integrity_failures(self) -> None:
        create_capture(self.root)
        host_path = self.root / "host" / "logs" / "proxy.jsonl"
        host_path.write_bytes(
            host_path.read_bytes() +
            (b'{"order":' + b"9" * 5000 + b'}\n') +
            (b"[" * 256 + b"0" + b"]" * 256 + b"\n"))

        report = evidence.analyze_capture(self.root)
        self.assertEqual(report["evidence_integrity"]["status"], "failed")
        errors = "\n".join(report["evidence_integrity"]["errors"])
        self.assertIn("malformed proxy JSONL", errors)
        self.assertIn("nesting levels", errors)

    def test_boolean_lifecycle_success_code_is_not_integer_zero(self) -> None:
        create_capture(self.root)
        lifecycle_path = self.root / "host" / "run" / "trace.jsonl"
        events = read_jsonl(lifecycle_path)
        login = next(event for event in events if event.get("fn") == "EOS_Connect_Login")
        login["result"] = {"code": False}
        write_jsonl(lifecycle_path, events)

        report = evidence.analyze_capture(self.root)
        identity = self.criterion(report, "host_stable_valid_product_user_id")
        self.assertEqual(identity["status"], "failed")

        events = read_jsonl(lifecycle_path)
        login = next(event for event in events if event.get("fn") == "EOS_Connect_Login")
        login["result"] = {"name": "EOS_Success"}
        write_jsonl(lifecycle_path, events)
        report = evidence.analyze_capture(self.root)
        identity = self.criterion(report, "host_stable_valid_product_user_id")
        self.assertEqual(identity["status"], "failed")

    def test_call_only_nonretained_sdk_helpers_do_not_create_false_gaps(self) -> None:
        create_capture(self.root, call_only_helper=True)

        report = evidence.analyze_capture(self.root)
        self.assertEqual(report["evidence_integrity"]["status"], "passed")
        self.assertFalse(any(
            "no exactly bound return" in error
            for error in report["evidence_integrity"]["errors"]))

    def test_fixed_proxy_initialize_is_exactly_one_call_only_record(self) -> None:
        create_capture(self.root)
        host_path = self.root / "host" / "logs" / "proxy.jsonl"
        events = read_jsonl(host_path)
        initialize = next(
            event for event in events
            if event.get("function") == "EOS_Initialize")
        unexpected_return = dict(initialize)
        unexpected_return.update({
            "time_us": int(events[-1]["time_us"]) + 1,
            "order": len(events) + 1,
            "event_id": f"{RUN_ID}/host-role:{len(events) + 1}",
            "correlation_id": initialize["event_id"],
            "direction": "return",
            "request_order": initialize["order"],
            "result": 0,
        })
        events.append(unexpected_return)
        write_jsonl(host_path, events)

        report = evidence.analyze_capture(self.root)
        safety = self.criterion(
            report, "no_crash_deadlock_use_after_free_or_unbounded_growth")
        self.assertEqual(
            safety["subclaims"]["normal_proxy_and_emulator_shutdown"], "failed")
        self.assertEqual(safety["status"], "failed")

    def test_malformed_login_payload_and_contradictory_result_fail_closed(self) -> None:
        create_capture(self.root)
        lifecycle_path = self.root / "host" / "run" / "trace.jsonl"
        events = read_jsonl(lifecycle_path)
        login = next(event for event in events if event.get("fn") == "EOS_Connect_Login")
        login["payload"] = []
        write_jsonl(lifecycle_path, events)
        report = evidence.analyze_capture(self.root)
        self.assertEqual(report["evidence_integrity"]["status"], "failed")

        events = read_jsonl(lifecycle_path)
        login = next(event for event in events if event.get("fn") == "EOS_Connect_Login")
        login["payload"] = {"puid": "puid#0"}
        login["result"] = {"code": 0, "name": "EOS_UnexpectedError"}
        write_jsonl(lifecycle_path, events)
        report = evidence.analyze_capture(self.root)
        identity = self.criterion(report, "host_stable_valid_product_user_id")
        self.assertEqual(identity["status"], "failed")

    def test_filtered_lifecycle_sequence_gaps_are_allowed_but_must_start_at_zero(self) -> None:
        create_capture(self.root)
        lifecycle_path = self.root / "host" / "run" / "trace.jsonl"
        events = read_jsonl(lifecycle_path)
        events[1]["seq"] = 8
        events[2]["seq"] = 15
        write_jsonl(lifecycle_path, events)
        report = evidence.analyze_capture(self.root)
        self.assertFalse(any(
            "host lifecycle" in error
            for error in report["evidence_integrity"]["errors"]))

        events[0]["seq"] = 1
        write_jsonl(lifecycle_path, events)
        report = evidence.analyze_capture(self.root)
        self.assertEqual(report["evidence_integrity"]["status"], "failed")


if __name__ == "__main__":
    unittest.main()
