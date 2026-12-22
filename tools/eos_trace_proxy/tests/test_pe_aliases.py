#!/usr/bin/env python3
"""Regression coverage for PE aliases and unnamed ordinal proxy generation."""

from __future__ import annotations

import json
import pathlib
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "scripts"))
from pe import PeImage  # noqa: E402


def put_u16(image: bytearray, offset: int, value: int) -> None:
    struct.pack_into("<H", image, offset, value)


def put_u32(image: bytearray, offset: int, value: int) -> None:
    struct.pack_into("<I", image, offset, value)


def make_alias_fixture(path: pathlib.Path) -> None:
    image = bytearray(0x400)
    image[:2] = b"MZ"
    put_u32(image, 0x3C, 0x80)
    image[0x80:0x84] = b"PE\0\0"

    coff = 0x84
    put_u16(image, coff, 0x8664)
    put_u16(image, coff + 2, 1)
    put_u16(image, coff + 16, 0xF0)

    optional = coff + 20
    put_u16(image, optional, 0x20B)
    put_u32(image, optional + 108, 16)
    put_u32(image, optional + 112, 0x1000)
    put_u32(image, optional + 116, 0x100)

    section = optional + 0xF0
    image[section:section + 8] = b".edata\0\0"
    put_u32(image, section + 8, 0x200)
    put_u32(image, section + 12, 0x1000)
    put_u32(image, section + 16, 0x200)
    put_u32(image, section + 20, 0x200)

    export = 0x200
    put_u32(image, export + 16, 1)
    put_u32(image, export + 20, 1)
    put_u32(image, export + 24, 2)
    put_u32(image, export + 28, 0x1040)
    put_u32(image, export + 32, 0x1044)
    put_u32(image, export + 36, 0x104C)
    put_u32(image, 0x240, 0x2000)
    put_u32(image, 0x244, 0x1050)
    put_u32(image, 0x248, 0x1058)
    put_u16(image, 0x24C, 0)
    put_u16(image, 0x24E, 0)
    image[0x250:0x256] = b"EOS_A\0"
    image[0x258:0x25E] = b"EOS_B\0"
    path.write_bytes(image)


def make_ordinal_fixture(path: pathlib.Path) -> None:
    image = bytearray(0x400)
    image[:2] = b"MZ"
    put_u32(image, 0x3C, 0x80)
    image[0x80:0x84] = b"PE\0\0"

    coff = 0x84
    put_u16(image, coff, 0x8664)
    put_u16(image, coff + 2, 1)
    put_u16(image, coff + 16, 0xF0)

    optional = coff + 20
    put_u16(image, optional, 0x20B)
    put_u32(image, optional + 108, 16)
    put_u32(image, optional + 112, 0x1000)
    put_u32(image, optional + 116, 0x100)

    section = optional + 0xF0
    image[section:section + 8] = b".edata\0\0"
    put_u32(image, section + 8, 0x200)
    put_u32(image, section + 12, 0x1000)
    put_u32(image, section + 16, 0x200)
    put_u32(image, section + 20, 0x200)

    export = 0x200
    put_u32(image, export + 16, 7)
    put_u32(image, export + 20, 1)
    put_u32(image, export + 24, 0)
    put_u32(image, export + 28, 0x1040)
    put_u32(image, 0x240, 0x2000)
    path.write_bytes(image)


def make_legacy_named_fixture(path: pathlib.Path) -> None:
    """Create one named x64 export that is deliberately absent from headers."""
    image = bytearray(0x400)
    image[:2] = b"MZ"
    put_u32(image, 0x3C, 0x80)
    image[0x80:0x84] = b"PE\0\0"

    coff = 0x84
    put_u16(image, coff, 0x8664)
    put_u16(image, coff + 2, 1)
    put_u16(image, coff + 16, 0xF0)

    optional = coff + 20
    put_u16(image, optional, 0x20B)
    put_u32(image, optional + 108, 16)
    put_u32(image, optional + 112, 0x1000)
    put_u32(image, optional + 116, 0x100)

    section = optional + 0xF0
    image[section:section + 8] = b".edata\0\0"
    put_u32(image, section + 8, 0x200)
    put_u32(image, section + 12, 0x1000)
    put_u32(image, section + 16, 0x200)
    put_u32(image, section + 20, 0x200)

    export = 0x200
    put_u32(image, export + 16, 41)
    put_u32(image, export + 20, 1)
    put_u32(image, export + 24, 1)
    put_u32(image, export + 28, 0x1040)
    put_u32(image, export + 32, 0x1044)
    put_u32(image, export + 36, 0x1048)
    put_u32(image, 0x240, 0x2000)
    put_u32(image, 0x244, 0x1050)
    put_u16(image, 0x248, 0)
    image[0x250:0x25B] = b"EOS_Legacy\0"
    path.write_bytes(image)


def main() -> int:
    with tempfile.TemporaryDirectory() as directory:
        fixture = pathlib.Path(directory) / "aliases.dll"
        make_alias_fixture(fixture)
        exports = PeImage(fixture).exports()
        assert [(item.name, item.ordinal) for item in exports] == [
            ("EOS_A", 1), ("EOS_B", 1),
        ]
        headers = pathlib.Path(directory) / "headers"
        headers.mkdir()
        (headers / "fixture.h").write_text(
            "EOS_DECLARE_FUNC(void) EOS_A();\nEOS_DECLARE_FUNC(void) EOS_B();\n",
            encoding="utf-8",
        )
        wrapped = pathlib.Path(directory) / "wrapped.txt"
        wrapped.write_text("", encoding="utf-8")
        tool = pathlib.Path(__file__).resolve().parents[1]
        generated = pathlib.Path(directory) / "generated"
        rejected = subprocess.run([
            sys.executable, str(tool / "scripts" / "generate_proxy_def.py"),
            "--headers", str(headers), "--wrapped", str(wrapped),
            "--output", str(generated / "proxy.def"),
            "--anchors", str(generated / "anchors.cpp"),
            "--stubs", str(generated / "stubs.asm"),
            "--manifest", str(generated / "manifest.json"),
            "--original", str(fixture),
        ], capture_output=True, text=True)
        assert rejected.returncode == 2 and "aliases sharing an ordinal" in rejected.stderr

        ordinal_fixture = pathlib.Path(directory) / "ordinal.dll"
        make_ordinal_fixture(ordinal_fixture)
        ordinal_generated = pathlib.Path(directory) / "ordinal-generated"
        subprocess.run([
            sys.executable, str(tool / "scripts" / "generate_proxy_def.py"),
            "--headers", str(headers), "--wrapped", str(wrapped),
            "--output", str(ordinal_generated / "proxy.def"),
            "--anchors", str(ordinal_generated / "anchors.cpp"),
            "--stubs", str(ordinal_generated / "stubs.asm"),
            "--manifest", str(ordinal_generated / "manifest.json"),
            "--original", str(ordinal_fixture),
        ], check=True)
        definition = (ordinal_generated / "proxy.def").read_text(encoding="utf-8")
        anchors = (ordinal_generated / "anchors.cpp").read_text(encoding="utf-8")
        assert "__eos_ordinal_7=EOSSDKOriginal.#7 @7 NONAME" in definition
        assert 'extern "C" void __eos_ordinal_7() {}' in anchors

        legacy_fixture = pathlib.Path(directory) / "legacy.dll"
        make_legacy_named_fixture(legacy_fixture)
        legacy_generated = pathlib.Path(directory) / "legacy-generated"
        subprocess.run([
            sys.executable, str(tool / "scripts" / "generate_proxy_def.py"),
            "--headers", str(headers), "--wrapped", str(wrapped),
            "--output", str(legacy_generated / "proxy.def"),
            "--anchors", str(legacy_generated / "anchors.cpp"),
            "--stubs", str(legacy_generated / "stubs.asm"),
            "--manifest", str(legacy_generated / "manifest.json"),
            "--original", str(legacy_fixture),
        ], check=True)
        legacy_definition = (legacy_generated / "proxy.def").read_text(encoding="utf-8")
        legacy_anchors = (legacy_generated / "anchors.cpp").read_text(encoding="utf-8")
        legacy_stubs = (legacy_generated / "stubs.asm").read_text(encoding="ascii")
        legacy_manifest = json.loads(
            (legacy_generated / "manifest.json").read_text(encoding="utf-8"))
        assert "EOS_Legacy=__eos_trace_stub_0001 @41" in legacy_definition
        assert "EOSSDKOriginal.EOS_Legacy" not in legacy_definition
        assert "EOS_Legacy" not in legacy_anchors
        assert '__eos_trace_name_0001 BYTE "EOS_Legacy", 0' in legacy_stubs
        assert legacy_manifest["export_count"] == 1
        assert legacy_manifest["wrapped_count"] == 1
        assert legacy_manifest["generic_call_wrapper_count"] == 1
        assert legacy_manifest["untraced_forwarder_count"] == 0
        assert legacy_manifest["exports"][0]["trace_mode"] == "generic_call"
        assert legacy_manifest["exports"][0]["declared_in"] is None
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
