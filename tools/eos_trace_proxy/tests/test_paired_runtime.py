#!/usr/bin/env python3
"""Run the inert proxy fixture twice and verify privacy-safe paired evidence."""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import subprocess
import sys
import tempfile


def read_trace(path: pathlib.Path) -> list[dict[str, object]]:
    return [json.loads(line) for line in path.read_text(encoding="utf-8").splitlines()
            if line.strip()]


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--probe", required=True, type=pathlib.Path)
    parser.add_argument("--proxy", required=True, type=pathlib.Path)
    args = parser.parse_args()

    run_id = "paired-runtime-smoke"
    identity_key = "0123456789abcdef" * 4
    tool = pathlib.Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory() as directory:
        root = pathlib.Path(directory)
        traces = {}
        trace_paths = {}
        for instance in ("host", "client"):
            trace = root / f"{instance}.jsonl"
            environment = os.environ.copy()
            environment.update({
                "EOS_TRACE_PROXY_RUN_ID": run_id,
                "EOS_TRACE_PROXY_INSTANCE_ID": instance,
                "EOS_TRACE_PROXY_IDENTITY_KEY": identity_key,
            })
            subprocess.run([str(args.probe), str(args.proxy), str(trace)],
                           env=environment, check=True)
            rendered = trace.read_text(encoding="utf-8")
            assert identity_key not in rendered
            assert "stable-product-user-00000001" not in rendered
            assert "fixture-lobby-a" not in rendered and "fixture-lobby-b" not in rendered
            traces[instance] = read_trace(trace)
            trace_paths[instance] = trace

        namespaces = set()
        event_ids = set()
        owner_ids = {}
        lobby_ids = {}
        for instance, events in traces.items():
            assert events
            for event in events:
                assert event["run_id"] == run_id
                assert event["instance_id"] == instance
                assert event["pairing_ready"] is True
                namespaces.add(event["identity_namespace"])
                expected_id = f"{run_id}/{instance}:{event['order']}"
                assert event["event_id"] == expected_id
                assert expected_id not in event_ids
                event_ids.add(expected_id)

            owners = [event["safe"]["owner_user"] for event in events
                      if event["function"] == "EOS_LobbyDetails_GetLobbyOwner" and
                      event["direction"] == "return"]
            assert len(owners) == 1 and owners[0].startswith("puid#")
            owner_ids[instance] = owners[0]
            lobby_ids[instance] = {
                event["safe"]["lobby_id"] for event in events
                if event["direction"] == "notification" and "lobby_id" in event["safe"]
            }
            assert lobby_ids[instance]

            by_correlation = {}
            for event in events:
                correlation = event.get("correlation_id")
                if correlation:
                    by_correlation.setdefault(correlation, []).append(event)
            callbacks_checked = 0
            for correlated in by_correlation.values():
                callbacks = [event for event in correlated if event["direction"] == "callback"]
                for callback in callbacks:
                    returned = [event for event in correlated
                                if event["direction"] == "return" and
                                event["function"] == callback["function"] and
                                event["safe"].get("async_dispatch") is True]
                    called = [event for event in correlated
                              if event["direction"] == "call" and
                              event["function"] == callback["function"]]
                    assert len(returned) == 1 and len(called) == 1
                    assert called[0]["order"] < returned[0]["order"] < callback["order"]
                    callbacks_checked += 1
            assert callbacks_checked >= 1

        assert len(namespaces) == 1
        assert owner_ids["host"] == owner_ids["client"]
        assert lobby_ids["host"] == lobby_ids["client"]

        summary_path = root / "paired-summary.json"
        subprocess.run([
            sys.executable, str(tool / "scripts" / "summarize_trace.py"),
            "--template", str(tool.parents[1] / "docs" / "compatibility" /
                              "ror2-eos-api-template.json"),
            "--trace", str(trace_paths["host"]), "--trace", str(trace_paths["client"]),
            "--output", str(summary_path),
        ], check=True)
        evidence = json.loads(summary_path.read_text(encoding="utf-8"))["paired_trace_evidence"]
        assert evidence["authoritative_pairing_ready"] is True
        assert evidence["shared_puid_count"] >= 1 and evidence["shared_lobby_count"] >= 1
        assert evidence["async_callback_deferral"]["proven_for_all_observed_callbacks"] is True
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
