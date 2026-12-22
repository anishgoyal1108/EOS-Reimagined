#!/usr/bin/env python3
"""Regression tests for the dependency-free game import census."""

import hashlib
import io
import json
import struct
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from tools.inspect_game import Pe, dotnet_pinvoke, main as inspect_main, scan_module  # noqa: E402


def _stream_header(name, offset, size):
    encoded = name.encode("ascii") + b"\0"
    encoded += b"\0" * ((-len(encoded)) & 3)
    return struct.pack("<II", offset, size) + encoded


def _implmap_fixture(
    table_stream="#~", wide_strings=False, wide_module_refs=False, invalid_field=False,
    include_implmap=True,
):
    strings = bytearray(b"\0")

    def add_string(value):
        offset = len(strings)
        strings.extend(value.encode("utf-8") + b"\0")
        return offset

    module_name = add_string("Synthetic.dll")
    field_name = add_string("NativeField")
    method_one = add_string("NativeMethodOne")
    method_two = add_string("NativeMethodTwo")
    eos_scope = add_string("EOSSDK-Win64-Shipping.dll")
    other_scope = add_string("kernel32.dll")
    eos_one = add_string("EOS_RealOne")
    eos_two = add_string("EOS_RealTwo")
    non_eos = add_string("GetLastError")
    add_string("EOS_NotAnImport")

    valid_tables = (0, 4, 6, 26, 28) if include_implmap else (0, 4, 6, 26)
    valid = sum(1 << table for table in valid_tables)
    heap_sizes = 0x01 if wide_strings else 0
    tables = bytearray(struct.pack("<IBBBBQQ", 0, 2, 0, heap_sizes, 1, valid, 0))
    module_ref_count = 0x10000 if wide_module_refs else 2
    counts = (1, 1, 2, module_ref_count, 3) if include_implmap else (1, 1, 2, module_ref_count)
    for count in counts:
        tables.extend(struct.pack("<I", count))

    string_index = lambda value: struct.pack("<I" if wide_strings else "<H", value)
    tables.extend(struct.pack("<H", 0) + string_index(module_name) + struct.pack("<HHH", 0, 0, 0))
    tables.extend(struct.pack("<H", 0) + string_index(field_name) + struct.pack("<H", 0))
    tables.extend(
        struct.pack("<IHH", 0, 0, 0x2010)
        + string_index(method_one)
        + struct.pack("<HH", 0, 1)
    )
    tables.extend(
        struct.pack("<IHH", 0, 0, 0x2010)
        + string_index(method_two)
        + struct.pack("<HH", 0, 1)
    )
    tables.extend(string_index(eos_scope) + string_index(other_scope))
    tables.extend(string_index(0) * (module_ref_count - 2))
    module_ref_index = lambda value: struct.pack("<I" if wide_module_refs else "<H", value)
    if include_implmap:
        # MemberForwarded uses one tag bit: Field row 1 == 2; MethodDef rows 1/2 == 3/5.
        tables.extend(
            struct.pack("<HH", 0x0100, 3) + string_index(eos_one) + module_ref_index(1)
        )
        second_member = 2 if invalid_field else 5
        tables.extend(
            struct.pack("<HH", 0x0200, second_member)
            + string_index(eos_two)
            + module_ref_index(1)
        )
        tables.extend(
            struct.pack("<HH", 0x0300, 3) + string_index(non_eos) + module_ref_index(2)
        )

    # VersionLength includes the four-byte padding in the metadata root.
    version = b"v4.0.30319\0\0"
    prefix = (
        struct.pack("<4sHHII", b"BSJB", 1, 1, 0, len(version))
        + version
        + struct.pack("<HH", 0, 2)
    )
    header_size = len(prefix) + len(_stream_header(table_stream, 0, 0)) + len(
        _stream_header("#Strings", 0, 0)
    )
    tables_offset = header_size
    padded_tables = bytes(tables) + b"\0" * ((-len(tables)) & 3)
    strings_offset = tables_offset + len(padded_tables)
    headers = _stream_header(table_stream, tables_offset, len(tables)) + _stream_header(
        "#Strings", strings_offset, len(strings)
    )
    return prefix + headers + padded_tables + bytes(strings)


def _delay_import_fixture(values_are_va=False, plus=False, high_name_rva=False):
    """Build the small Pe surface needed to exercise delay descriptors without loading a DLL."""
    pe = Pe.__new__(Pe)
    pe.data = bytearray(0x1000)
    pe.plus = plus
    pe.image_base = 0x400000
    pe.sections = [(0x1000, 0x1000, 0, 0x1000)]
    pe.dirs = [(0, 0) for _ in range(14)]
    pe.dirs[13] = (0x1100, 64)

    dll_name_rva = 0x1200
    thunk_rva = 0x1300
    hint_name_rva = 0x80000000 if high_name_rva else 0x1400
    wrong_hmodule_rva = 0x1500
    if high_name_rva:
        pe.sections.append((hint_name_rva, 0x200, 0x600, 0x200))

    descriptor_value = lambda rva: rva + pe.image_base if values_are_va else rva
    struct.pack_into(
        "<8I",
        pe.data,
        0x100,
        0 if values_are_va else 1,
        descriptor_value(dll_name_rva),
        descriptor_value(wrong_hmodule_rva),
        0,
        descriptor_value(thunk_rva),
        0,
        0,
        0,
    )
    dll_name = b"EOSSDK-Win64-Shipping.dll\0"
    pe.data[0x200 : 0x200 + len(dll_name)] = dll_name
    pe.data[0x500 : 0x500 + 10] = b"wrong.dll\0"
    thunk_value = descriptor_value(hint_name_rva)
    struct.pack_into("<Q" if plus else "<I", pe.data, 0x300, thunk_value)
    hint_name_offset = 0x600 if high_name_rva else 0x400
    struct.pack_into("<H", pe.data, hint_name_offset, 7)
    pe.data[hint_name_offset + 2 : hint_name_offset + 12] = b"EOS_Delay\0"
    return pe


class DelayImportTests(unittest.TestCase):
    def test_rva_descriptor_uses_dll_name_and_import_name_table_fields(self):
        pe = _delay_import_fixture()

        self.assertEqual(
            pe.imports(13), {"EOSSDK-Win64-Shipping.dll": ["EOS_Delay"]}
        )

    def test_legacy_va_descriptor_converts_descriptor_and_thunk_values(self):
        pe = _delay_import_fixture(values_are_va=True)

        self.assertEqual(
            pe.imports(13), {"EOSSDK-Win64-Shipping.dll": ["EOS_Delay"]}
        )

    def test_pe32_plus_thunk_preserves_the_full_non_ordinal_rva(self):
        pe = _delay_import_fixture(plus=True, high_name_rva=True)

        self.assertEqual(
            pe.imports(13), {"EOSSDK-Win64-Shipping.dll": ["EOS_Delay"]}
        )


class ImplMapTests(unittest.TestCase):
    def test_only_implmap_rows_are_reported(self):
        diagnostic = {}
        entries = dotnet_pinvoke(_implmap_fixture(), diagnostic)

        self.assertEqual(
            [entry["import_name"] for entry in entries],
            ["EOS_RealOne", "EOS_RealTwo", "GetLastError"],
        )
        self.assertNotIn("EOS_NotAnImport", {entry["import_name"] for entry in entries})
        self.assertEqual(entries[0]["module_name"], "Synthetic.dll")
        self.assertEqual(entries[0]["import_scope"], "EOSSDK-Win64-Shipping.dll")
        self.assertEqual(entries[0]["member_table"], "MethodDef")
        self.assertEqual(entries[0]["member_token"], "0x06000001")
        self.assertEqual(entries[0]["member_name"], "NativeMethodOne")
        self.assertEqual(entries[0]["member_flags"], 0x2010)
        self.assertEqual(entries[1]["member_table"], "MethodDef")
        self.assertEqual(entries[1]["member_token"], "0x06000002")
        self.assertEqual(entries[1]["member_name"], "NativeMethodTwo")
        self.assertEqual(entries[2]["import_scope"], "kernel32.dll")
        self.assertEqual(diagnostic, {"status": "exact", "row_count": 3})

    def test_malformed_input_is_distinct_from_an_exact_empty_census(self):
        fixture = _implmap_fixture()
        for malformed in (fixture[:-3], b"not metadata"):
            diagnostic = {}
            self.assertEqual(dotnet_pinvoke(malformed, diagnostic), [])
            self.assertEqual(diagnostic["status"], "malformed")
            self.assertTrue(diagnostic["error"])

    def test_invalid_field_target_is_not_counted_as_a_pinvoke_requirement(self):
        diagnostic = {}

        self.assertEqual(dotnet_pinvoke(_implmap_fixture(invalid_field=True), diagnostic), [])
        self.assertEqual(diagnostic["status"], "malformed")
        self.assertIn("MethodDef", diagnostic["error"])

    def test_valid_metadata_without_implmap_is_an_exact_empty_census(self):
        diagnostic = {}

        self.assertEqual(
            dotnet_pinvoke(_implmap_fixture(include_implmap=False), diagnostic), []
        )
        self.assertEqual(diagnostic, {"status": "no_implmap", "row_count": 0})

    def test_uncompressed_tables_and_four_byte_string_indexes(self):
        entries = dotnet_pinvoke(_implmap_fixture(table_stream="#-", wide_strings=True))

        self.assertEqual(
            [entry["import_name"] for entry in entries],
            ["EOS_RealOne", "EOS_RealTwo", "GetLastError"],
        )
        self.assertEqual(entries[0]["member_token"], "0x06000001")
        self.assertEqual(entries[1]["member_token"], "0x06000002")

    def test_four_byte_table_indexes(self):
        entries = dotnet_pinvoke(_implmap_fixture(wide_module_refs=True))

        self.assertEqual(entries[0]["import_scope"], "EOSSDK-Win64-Shipping.dll")
        self.assertEqual(entries[2]["import_scope"], "kernel32.dll")

    def test_unparseable_suffix_candidate_makes_the_census_incomplete(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            bad_module = root / "broken.dll"
            emulator = root / "emulator.dll"
            report_path = root / "report.json"
            bad_module.write_bytes(b"not a PE image")
            emulator.write_bytes(b"also not a PE image")

            with self.assertRaisesRegex(ValueError, "unrecognized module format"):
                scan_module(bad_module, set())
            arguments = [
                "inspect_game.py",
                str(bad_module),
                "--our-library",
                str(emulator),
                "--out",
                str(report_path),
            ]
            with patch.object(sys, "argv", arguments), redirect_stdout(io.StringIO()):
                self.assertEqual(inspect_main(), 1)

            report = json.loads(report_path.read_text(encoding="utf-8"))
            self.assertEqual(report["census"]["module_candidates"], 1)
            self.assertEqual(report["census"]["modules_scanned"], 0)
            self.assertEqual(report["census"]["module_error_count"], 1)
            self.assertFalse(report["census"]["complete"])


class CheckedInventoryTests(unittest.TestCase):
    def test_portable_inventory_is_exact_and_matches_compatibility_manifest(self):
        inventory_path = ROOT / "docs" / "compatibility" / "ror2-eos-import-census.json"
        manifest_path = ROOT / "docs" / "compatibility" / "ror2-eos-api.json"
        inventory_bytes = inventory_path.read_bytes()
        inventory = json.loads(inventory_bytes)
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        summary = inventory["summary"]
        entries = inventory["imports"]["managed_pinvoke"]
        module_ids = {module["id"] for module in inventory["modules"]}

        self.assertEqual(len(entries), summary["managed_pinvoke_rows"])
        self.assertEqual(
            len({entry["import_name"] for entry in entries}),
            summary["managed_pinvoke_unique"],
        )
        self.assertEqual(summary["managed_pinvoke_rows"], 615)
        self.assertEqual(summary["managed_pinvoke_unique"], 613)
        self.assertEqual(summary["module_candidates"], 161)
        self.assertEqual(summary["modules_scanned"], 161)
        self.assertEqual(summary["module_error_count"], 0)
        self.assertTrue(summary["complete"])
        self.assertEqual(summary["dynamic_resolver_linked_unique"], 0)
        self.assertEqual(summary["missing_from_emulator_unique"], 0)
        self.assertTrue(all(entry["module"] in module_ids for entry in entries))
        self.assertNotIn(b"D:\\", inventory_bytes)
        self.assertNotIn(b"C:\\Users\\", inventory_bytes)

        recorded = manifest["static_analysis"]["static_module_import_census"]
        self.assertEqual(recorded["module_candidates"], summary["module_candidates"])
        self.assertEqual(recorded["modules_scanned"], summary["modules_scanned"])
        self.assertEqual(recorded["module_error_count"], summary["module_error_count"])
        self.assertEqual(recorded["complete"], summary["complete"])
        self.assertEqual(recorded["managed_pinvoke_row_count"], len(entries))
        self.assertEqual(
            recorded["managed_pinvoke_unique_symbol_count"],
            len({entry["import_name"] for entry in entries}),
        )
        self.assertEqual(
            recorded["exact_inventory_sha256"].lower(),
            hashlib.sha256(inventory_bytes).hexdigest(),
        )


if __name__ == "__main__":
    unittest.main()
