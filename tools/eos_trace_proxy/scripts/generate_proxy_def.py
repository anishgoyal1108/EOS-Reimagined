#!/usr/bin/env python3
"""Generate the trace proxy's .def file from vendored headers or a genuine DLL."""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import re
import sys

from pe import Export, PeError, PeImage


DECLARATION = re.compile(
    r"EOS_DECLARE_FUNC\s*\([^;]*?\)\s*(EOS_[A-Za-z0-9_]+)\s*\(", re.DOTALL
)


def header_exports(headers: pathlib.Path) -> tuple[list[Export], dict[str, str]]:
    locations: dict[str, str] = {}
    for path in sorted(headers.glob("*.h")):
        text = path.read_text(encoding="utf-8", errors="strict")
        for name in DECLARATION.findall(text):
            if name in locations:
                raise ValueError(f"duplicate EOS declaration: {name}")
            locations[name] = path.name
    if not locations:
        raise ValueError(f"no EOS_DECLARE_FUNC declarations found under {headers}")
    return [Export(name, index + 1, 0, None) for index, name in enumerate(sorted(locations))], locations


def def_identifier(value: str) -> str:
    # link.exe treats quotes on a forwarder RHS as an internal symbol name.
    # Official EOS exports and our deliberately simple renamed module fit this
    # conservative grammar, keeping the generated .def unambiguous.
    if not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", value):
        raise ValueError(f"unsupported .def identifier: {value!r}")
    return value


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--headers", required=True, type=pathlib.Path)
    parser.add_argument("--wrapped", required=True, type=pathlib.Path)
    parser.add_argument("--output", required=True, type=pathlib.Path)
    parser.add_argument("--anchors", required=True, type=pathlib.Path,
                        help="generated no-op definitions required by link.exe when emitting forwarders")
    parser.add_argument("--stubs", required=True, type=pathlib.Path,
                        help="generated x64 MASM call-tracing trampolines")
    parser.add_argument("--manifest", required=True, type=pathlib.Path)
    parser.add_argument("--original", type=pathlib.Path,
                        help="genuine renamed DLL; preserves its exact export ordinals")
    parser.add_argument("--forward-module", default="EOSSDKOriginal")
    args = parser.parse_args()

    try:
        declared, locations = header_exports(args.headers)
        detailed_wrappers = {
            line.strip() for line in args.wrapped.read_text(encoding="utf-8").splitlines()
            if line.strip() and not line.lstrip().startswith("#")
        }
        declared_names = {item.name for item in declared}
        unknown_wrappers = sorted(detailed_wrappers - declared_names)
        if unknown_wrappers:
            raise ValueError(f"wrapped exports absent from headers: {', '.join(unknown_wrappers)}")

        source = "vendored_headers"
        source_sha256 = None
        exports = declared
        if args.original:
            image = PeImage(args.original)
            if not image.is_64_bit or image.machine != 0x8664:
                raise ValueError(f"{args.original}: expected Windows x64 (AMD64) DLL")
            exports = sorted(image.exports(), key=lambda item: item.ordinal)
            aliases: dict[int, list[str | None]] = {}
            for item in exports:
                aliases.setdefault(item.ordinal, []).append(item.name)
            duplicate_ordinals = {
                ordinal: names for ordinal, names in aliases.items() if len(names) > 1
            }
            if duplicate_ordinals:
                rendered = ", ".join(
                    f"@{ordinal}={names}" for ordinal, names in sorted(duplicate_ordinals.items())
                )
                raise ValueError(
                    "original contains export aliases sharing an ordinal; link.exe cannot reproduce "
                    f"duplicate ordinal assignments safely ({rendered})")
            source = "original_dll"
            source_sha256 = hashlib.sha256(args.original.read_bytes()).hexdigest()

        lines = ['LIBRARY "EOSSDK-Win64-Shipping"', "EXPORTS"]
        module = def_identifier(args.forward_module)
        manifest_exports = []
        anchors = [
            "// Generated solely to satisfy link.exe while it emits PE forwarders.",
            "// These functions are not exported as code; the .def entries point at the genuine DLL.",
        ]
        stub_data = []
        stub_code = []
        generic_stub_count = 0
        for item in exports:
            is_detailed = item.name in detailed_wrappers if item.name else False
            # A named export does not need a vendored declaration to use the
            # x64 argument-opaque trampoline.  The trampoline records only the
            # symbol name, preserves all ABI argument registers, and tail-jumps
            # to the genuine function resolved by name.  This lets an
            # original-derived build cover legacy SDK names that are absent
            # from the current headers without guessing their signatures or
            # inspecting potentially sensitive arguments.
            is_generic = bool(item.name and not is_detailed)
            is_wrapped = is_detailed or is_generic
            ordinal = f" @{item.ordinal}" if args.original else ""
            noname = " NONAME" if item.name is None else ""
            if item.name is None:
                internal = f"__eos_ordinal_{item.ordinal}"
                target = f"{module}.#{item.ordinal}"
                lines.append(f"    {internal}={target}{ordinal}{noname}")
                anchors.append(f'extern "C" void {internal}() {{}}')
                trace_mode = "forwarder_untraced"
            elif is_detailed:
                lines.append(f"    {def_identifier(item.name)}{ordinal}")
                trace_mode = "detailed"
            elif is_generic:
                generic_stub_count += 1
                stub = f"__eos_trace_stub_{generic_stub_count:04d}"
                label = f"__eos_trace_name_{generic_stub_count:04d}"
                lines.append(f"    {def_identifier(item.name)}={stub}{ordinal}")
                stub_data.append(f'{label} BYTE "{def_identifier(item.name)}", 0')
                stub_code.extend([
                    f"{stub} PROC FRAME",
                    "    sub rsp, 088h",
                    "    .allocstack 088h",
                    "    .endprolog",
                    "    mov QWORD PTR [rsp+020h], rcx",
                    "    mov QWORD PTR [rsp+028h], rdx",
                    "    mov QWORD PTR [rsp+030h], r8",
                    "    mov QWORD PTR [rsp+038h], r9",
                    "    movdqu XMMWORD PTR [rsp+040h], xmm0",
                    "    movdqu XMMWORD PTR [rsp+050h], xmm1",
                    "    movdqu XMMWORD PTR [rsp+060h], xmm2",
                    "    movdqu XMMWORD PTR [rsp+070h], xmm3",
                    f"    lea rcx, {label}",
                    "    call eos_trace_resolve_and_log",
                    "    mov r11, rax",
                    "    movdqu xmm0, XMMWORD PTR [rsp+040h]",
                    "    movdqu xmm1, XMMWORD PTR [rsp+050h]",
                    "    movdqu xmm2, XMMWORD PTR [rsp+060h]",
                    "    movdqu xmm3, XMMWORD PTR [rsp+070h]",
                    "    mov rcx, QWORD PTR [rsp+020h]",
                    "    mov rdx, QWORD PTR [rsp+028h]",
                    "    mov r8, QWORD PTR [rsp+030h]",
                    "    mov r9, QWORD PTR [rsp+038h]",
                    "    add rsp, 088h",
                    "    test r11, r11",
                    f"    jz {stub}_missing",
                    "    jmp r11",
                    f"{stub}_missing:",
                    "    xor eax, eax",
                    "    pxor xmm0, xmm0",
                    "    ret",
                    f"{stub} ENDP",
                    "",
                ])
                trace_mode = "generic_call"
            else:
                name = def_identifier(item.name)
                target = f"{module}.{name}"
                lines.append(f"    {name}={target}{ordinal}")
                anchors.append(f'extern "C" void {name}() {{}}')
                trace_mode = "forwarder_untraced"
            manifest_exports.append({
                "name": item.name,
                "ordinal": item.ordinal if args.original else None,
                "wrapped": is_wrapped,
                "trace_mode": trace_mode,
                "declared_in": locations.get(item.name) if item.name else None,
                "forwarder": None if is_wrapped else target,
            })

        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
        args.anchors.parent.mkdir(parents=True, exist_ok=True)
        args.anchors.write_text("\n".join(anchors) + "\n", encoding="utf-8", newline="\n")
        args.stubs.parent.mkdir(parents=True, exist_ok=True)
        args.stubs.write_text("\n".join([
            "; Generated x64 ABI-preserving call-tracing trampolines.",
            "OPTION CASEMAP:NONE",
            "EXTERN eos_trace_resolve_and_log:PROC",
            ".const",
            *stub_data,
            ".code",
            *stub_code,
            "END",
        ]) + "\n", encoding="ascii", newline="\n")
        args.manifest.parent.mkdir(parents=True, exist_ok=True)
        args.manifest.write_text(json.dumps({
            "schema_version": 1,
            "source": source,
            "source_path": str(args.original) if args.original else str(args.headers),
            "source_sha256": source_sha256,
            "forward_module": args.forward_module,
            "export_count": len(exports),
            "wrapped_count": sum(1 for item in manifest_exports if item["wrapped"]),
            "detailed_wrapper_count": sum(
                1 for item in manifest_exports if item["trace_mode"] == "detailed"),
            "generic_call_wrapper_count": generic_stub_count,
            "untraced_forwarder_count": sum(
                1 for item in manifest_exports if item["trace_mode"] == "forwarder_untraced"),
            "exports": manifest_exports,
        }, indent=2) + "\n", encoding="utf-8", newline="\n")
    except (OSError, PeError, ValueError) as error:
        print(error, file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
