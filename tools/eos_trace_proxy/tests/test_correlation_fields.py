#!/usr/bin/env python3
"""Verify the privacy-safe correlation fields with the inert two-process fixture."""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import subprocess
import tempfile


def read_trace(path: pathlib.Path) -> list[dict[str, object]]:
    return [json.loads(line) for line in path.read_text(encoding="utf-8").splitlines()
            if line.strip()]


def only(events: list[dict[str, object]], function: str, direction: str) -> dict[str, object]:
    matches = [event for event in events
               if event["function"] == function and event["direction"] == direction]
    assert len(matches) == 1, (function, direction, len(matches))
    return matches[0]


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--probe", required=True, type=pathlib.Path)
    parser.add_argument("--proxy", required=True, type=pathlib.Path)
    args = parser.parse_args()

    identity_key = "abcdef0123456789" * 4
    run_id = "correlation-smoke"
    traces: dict[str, list[dict[str, object]]] = {}
    with tempfile.TemporaryDirectory() as directory:
        root = pathlib.Path(directory)
        for instance in ("host", "client"):
            trace_path = root / f"{instance}.jsonl"
            environment = os.environ.copy()
            environment.update({
                "EOS_TRACE_PROXY_IDENTITY_KEY": identity_key,
                "EOS_TRACE_PROXY_RUN_ID": run_id,
                "EOS_TRACE_PROXY_INSTANCE_ID": instance,
            })
            subprocess.run([str(args.probe), str(args.proxy), str(trace_path)],
                           check=True, env=environment)
            rendered = trace_path.read_text(encoding="utf-8")
            for secret in (identity_key, "fixture-lobby-a", "fixture-build-secret",
                           "fixture-user-host", "fixture-user-client"):
                assert secret not in rendered
            traces[instance] = read_trace(trace_path)

        namespaces: set[str] = set()
        lobby_tokens: dict[str, str] = {}
        attribute_tokens: dict[str, str] = {}
        rosters: dict[str, set[str]] = {}
        for instance, events in traces.items():
            assert events and all(event["pairing_ready"] is True for event in events)
            assert all(event["run_id"] == run_id and event["instance_id"] == instance
                       for event in events)
            assert all("tick_order" in event for event in events)
            assert not [event for event in events if event["direction"] == "proxy_error"]
            namespaces.update(event["identity_namespace"] for event in events)

            find_call = only(events, "EOS_LobbySearch_Find", "call")
            find_return = only(events, "EOS_LobbySearch_Find", "return")
            find_callback = only(events, "EOS_LobbySearch_Find", "callback")
            tick_call = only(events, "EOS_Platform_Tick", "call")
            tick_return = only(events, "EOS_Platform_Tick", "return")
            assert find_call["safe"]["search_handle"].startswith("search#")
            assert find_call["correlation_id"] == find_return["correlation_id"]
            assert find_call["correlation_id"] == find_callback["correlation_id"]
            assert find_call["order"] < find_return["order"] < tick_call["order"]
            assert find_callback["tick_order"] == tick_call["order"]
            assert tick_return["tick_order"] == tick_call["order"]
            assert tick_call["order"] < find_callback["order"] < tick_return["order"]

            count = only(events, "EOS_LobbySearch_GetSearchResultCount", "return")
            copied = only(events, "EOS_LobbySearch_CopySearchResultByIndex", "return")
            info = only(events, "EOS_LobbyDetails_CopyInfo", "return")
            assert count["safe"]["search_handle"] == find_call["safe"]["search_handle"]
            assert count["safe"]["count"] == 1
            assert copied["safe"]["search_handle"] == find_call["safe"]["search_handle"]
            assert copied["safe"]["search_index"] == 0
            assert copied["safe"]["details_handle"].startswith("details#")
            assert info["safe"]["details_handle"] == copied["safe"]["details_handle"]
            assert info["safe"]["search_handle"] == copied["safe"]["search_handle"]
            assert info["safe"]["lobby_id"].startswith("lobby#")
            assert info["safe"]["owner_user"].startswith("puid#")
            assert info["safe"]["permission"] == 0
            assert info["safe"]["max_members"] == 4
            lobby_tokens[instance] = info["safe"]["lobby_id"]

            attribute = only(events, "EOS_LobbyDetails_CopyAttributeByKey", "return")
            assert attribute["safe"]["details_handle"] == copied["safe"]["details_handle"]
            assert attribute["safe"]["lobby_id"] == info["safe"]["lobby_id"]
            assert attribute["safe"]["attribute"]["key"] == "build_id"
            assert attribute["safe"]["attribute"]["value_redacted"] is True
            assert attribute["safe"]["attribute"]["value_hmac"].startswith("attr#")
            attribute_tokens[instance] = attribute["safe"]["attribute"]["value_hmac"]

            member_count = only(events, "EOS_LobbyDetails_GetMemberCount", "return")
            member_events = [event for event in events
                             if event["function"] == "EOS_LobbyDetails_GetMemberByIndex" and
                             event["direction"] == "return"]
            assert member_count["safe"]["count"] == 2 and len(member_events) == 2
            assert all(event["safe"]["details_handle"] == copied["safe"]["details_handle"]
                       and event["safe"]["lobby_id"] == info["safe"]["lobby_id"]
                       for event in member_events)
            rosters[instance] = {event["safe"]["member_user"] for event in member_events}
            assert len(rosters[instance]) == 2

        assert len(namespaces) == 1
        assert lobby_tokens["host"] == lobby_tokens["client"]
        assert attribute_tokens["host"] == attribute_tokens["client"]
        assert rosters["host"] == rosters["client"]
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
