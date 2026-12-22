#!/usr/bin/env python3
"""Verify exact x64 export parity and PE routing behavior before game launch."""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import re
import sys

from pe import PeError, PeImage


DECLARATION = re.compile(
    r"EOS_DECLARE_FUNC\s*\([^;]*?\)\s*(EOS_[A-Za-z0-9_]+)\s*\(", re.DOTALL
)


def declared_exports(headers: pathlib.Path) -> set[str]:
    result: set[str] = set()
    for path in headers.glob("*.h"):
        result.update(DECLARATION.findall(path.read_text(encoding="utf-8")))
    return result


def export_key(item):
    return (item.name, item.ordinal)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--proxy", required=True, type=pathlib.Path)
    parser.add_argument("--original", required=True, type=pathlib.Path)
    parser.add_argument("--headers", required=True, type=pathlib.Path)
    parser.add_argument("--wrapped", required=True, type=pathlib.Path)
    parser.add_argument("--manifest", required=True, type=pathlib.Path,
                        help="original-derived proxy-exports.json")
    parser.add_argument("--forward-module", default="EOSSDKOriginal")
    parser.add_argument("--json-report", type=pathlib.Path)
    args = parser.parse_args()
    try:
        proxy_image = PeImage(args.proxy)
        original_image = PeImage(args.original)
        wrapped = {
            line.strip() for line in args.wrapped.read_text(encoding="utf-8").splitlines()
            if line.strip() and not line.lstrip().startswith("#")
        }
        declared = declared_exports(args.headers)
        if not wrapped <= declared:
            raise ValueError("detailed wrapper list contains exports absent from vendored headers")
        manifest = json.loads(args.manifest.read_text(encoding="utf-8"))
        if not isinstance(manifest, dict):
            raise ValueError("proxy export manifest must be a JSON object")
        proxy = {export_key(item): item for item in proxy_image.exports()}
        original = {export_key(item): item for item in original_image.exports()}
        missing = sorted(original.keys() - proxy.keys(), key=lambda item: (item[1], item[0] or ""))
        extra = sorted(proxy.keys() - original.keys(), key=lambda item: (item[1], item[0] or ""))
        behavior_errors: list[dict[str, object]] = []
        for key in sorted(proxy.keys() & original.keys(), key=lambda item: (item[1], item[0] or "")):
            item = proxy[key]
            name, ordinal = key
            if name is not None:
                if item.forwarder is not None:
                    behavior_errors.append({"name": name, "ordinal": ordinal,
                                            "problem": "named export unexpectedly uses a native PE forwarder",
                                            "actual": item.forwarder})
            else:
                expected = f"{args.forward_module}.#{ordinal}"
                if item.forwarder != expected:
                    behavior_errors.append({"name": name, "ordinal": ordinal,
                                            "problem": "forwarder target mismatch",
                                            "expected": expected, "actual": item.forwarder})

        manifest_errors: list[dict[str, object]] = []
        expected_digest = hashlib.sha256(args.original.read_bytes()).hexdigest()
        if manifest.get("schema_version") != 1:
            manifest_errors.append({"problem": "unsupported manifest schema version",
                                    "actual": manifest.get("schema_version")})
        if manifest.get("source") != "original_dll":
            manifest_errors.append({"problem": "manifest is not original-derived",
                                    "actual": manifest.get("source")})
        if manifest.get("source_sha256") != expected_digest:
            manifest_errors.append({"problem": "manifest original digest mismatch",
                                    "expected": expected_digest,
                                    "actual": manifest.get("source_sha256")})
        if manifest.get("forward_module") != args.forward_module:
            manifest_errors.append({"problem": "manifest forward module mismatch",
                                    "expected": args.forward_module,
                                    "actual": manifest.get("forward_module")})

        manifest_items = manifest.get("exports")
        manifest_by_key: dict[tuple[str | None, int], dict[str, object]] = {}
        if not isinstance(manifest_items, list):
            manifest_errors.append({"problem": "manifest exports is not an array"})
        else:
            for index, entry in enumerate(manifest_items):
                if not isinstance(entry, dict):
                    manifest_errors.append({"problem": "manifest export is not an object",
                                            "index": index})
                    continue
                name = entry.get("name")
                ordinal = entry.get("ordinal")
                if (not (name is None or isinstance(name, str))
                        or not isinstance(ordinal, int) or isinstance(ordinal, bool)
                        or ordinal <= 0):
                    manifest_errors.append({"problem": "manifest export key is invalid",
                                            "index": index, "name": name,
                                            "ordinal": ordinal})
                    continue
                key = (name, ordinal)
                if key in manifest_by_key:
                    manifest_errors.append({"problem": "duplicate manifest export",
                                            "name": key[0], "ordinal": key[1]})
                    continue
                manifest_by_key[key] = entry

        manifest_missing = sorted(original.keys() - manifest_by_key.keys(),
                                  key=lambda item: (item[1], item[0] or ""))
        manifest_extra = sorted(manifest_by_key.keys() - original.keys(),
                                key=lambda item: (item[1], item[0] or ""))
        for name, ordinal in manifest_missing:
            manifest_errors.append({"problem": "manifest is missing original export",
                                    "name": name, "ordinal": ordinal})
        for name, ordinal in manifest_extra:
            manifest_errors.append({"problem": "manifest contains non-original export",
                                    "name": name, "ordinal": ordinal})

        for key in sorted(original.keys() & manifest_by_key.keys(),
                          key=lambda item: (item[1], item[0] or "")):
            name, ordinal = key
            entry = manifest_by_key[key]
            expected_mode = (
                "forwarder_untraced" if name is None else
                "detailed" if name in wrapped else
                "generic_call"
            )
            expected_forwarder = f"{args.forward_module}.#{ordinal}" if name is None else None
            expected_wrapped = name is not None
            if (entry.get("trace_mode") != expected_mode
                    or entry.get("forwarder") != expected_forwarder
                    or entry.get("wrapped") is not expected_wrapped):
                manifest_errors.append({
                    "problem": "manifest routing classification mismatch",
                    "name": name,
                    "ordinal": ordinal,
                    "expected_trace_mode": expected_mode,
                    "actual_trace_mode": entry.get("trace_mode"),
                    "expected_forwarder": expected_forwarder,
                    "actual_forwarder": entry.get("forwarder"),
                    "expected_wrapped": expected_wrapped,
                    "actual_wrapped": entry.get("wrapped"),
                })

        expected_counts = {
            "export_count": len(original),
            "wrapped_count": sum(1 for name, _ordinal in original if name is not None),
            "detailed_wrapper_count": sum(1 for name, _ordinal in original if name in wrapped),
            "generic_call_wrapper_count": sum(
                1 for name, _ordinal in original if name is not None and name not in wrapped),
            "untraced_forwarder_count": sum(1 for name, _ordinal in original if name is None),
        }
        for field, expected in expected_counts.items():
            if manifest.get(field) != expected:
                manifest_errors.append({"problem": "manifest coverage count mismatch",
                                        "field": field, "expected": expected,
                                        "actual": manifest.get(field)})
        report = {
            "schema_version": 1,
            "proxy": str(args.proxy),
            "original": str(args.original),
            "proxy_machine": f"0x{proxy_image.machine:04x}",
            "original_machine": f"0x{original_image.machine:04x}",
            "proxy_is_64_bit": proxy_image.is_64_bit,
            "original_is_64_bit": original_image.is_64_bit,
            "missing": [{"name": name, "ordinal": ordinal} for name, ordinal in missing],
            "extra": [{"name": name, "ordinal": ordinal} for name, ordinal in extra],
            "behavior_errors": behavior_errors,
            "manifest_errors": manifest_errors,
            "original_export_count": len(original),
            "proxy_export_count": len(proxy),
            "call_traced_named_export_count": sum(
                1 for name, _ordinal in original if name is not None),
            "locally_implemented_vendored_header_exports": sum(
                1 for name, _ordinal in original if name in declared),
            "generic_call_traced_original_only_exports": sum(
                1 for name, _ordinal in original if name is not None and name not in declared),
            "untraced_original_only_or_ordinal_exports": sum(
                1 for name, _ordinal in original if name is None),
        }
        report["ok"] = (
            proxy_image.is_64_bit and original_image.is_64_bit
            and proxy_image.machine == original_image.machine == 0x8664
            and not missing and not extra and not behavior_errors and not manifest_errors
        )
        rendered = json.dumps(report, indent=2) + "\n"
        if args.json_report:
            args.json_report.parent.mkdir(parents=True, exist_ok=True)
            args.json_report.write_text(rendered, encoding="utf-8", newline="\n")
        print(rendered, end="")
        return 0 if report["ok"] else 1
    except (OSError, PeError, ValueError) as error:
        print(error, file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
