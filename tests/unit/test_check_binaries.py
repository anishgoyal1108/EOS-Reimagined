#!/usr/bin/env python3

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

import binary_fixtures

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))

import check_binaries  # noqa: E402


class check_binaries_tests(unittest.TestCase):
    def test_debug_sections_are_found_by_short_and_by_long_name(self):
        self.assertEqual(check_binaries.problems(binary_fixtures.pe([".text", ".rdata"])), [])
        for name in (".debug", ".debug_info", ".debug_line_str"):
            with self.subTest(name=name):
                found = check_binaries.problems(binary_fixtures.pe([".text", name]))
                self.assertEqual(len(found), 1)
                self.assertIn("debug data", found[0])

    def test_a_program_brings_its_cxx_runtime_and_a_library_may_not(self):
        libraries = ["libc.so.6", "libstdc++.so.6", "libgcc_s.so.1"]
        self.assertEqual(
            check_binaries.problems(binary_fixtures.elf(libraries, [], is_program=True)),
            ["needs libstdc++.so.6", "needs libgcc_s.so.1"])
        self.assertEqual(check_binaries.problems(binary_fixtures.elf(libraries, [])), [])

    def test_versions_up_to_the_oldest_linux_pass(self):
        known = ["GLIBC_2.2.5", "GLIBC_2.35", "GLIBCXX_3.4.9", "GLIBCXX_3.4.30", "CXXABI_1.3.13",
                 "GCC_3.0", "LIBFOO_99"]
        self.assertEqual(check_binaries.problems(binary_fixtures.elf([], known)), [])
        for version in ("GLIBC_2.36", "GLIBC_2.100", "GLIBC_ABI_DT_RELR", "GLIBCXX_3.4.31",
                        "CXXABI_1.3.14"):
            with self.subTest(version=version):
                data = binary_fixtures.elf([], known + [version])
                found = check_binaries.problems(data)
                self.assertEqual(len(found), 1)
                self.assertIn(version, found[0])
                self.assertEqual(check_binaries.problems(data, any_linux=True), [])

    def test_a_cut_file_is_damaged(self):
        for data in (binary_fixtures.pe([".debug_info"]), binary_fixtures.elf([], ["GLIBC_2.35"])):
            self.assertEqual(check_binaries.problems(data[:70]), ["is damaged"])

    def test_command_line_names_the_file_and_fails(self):
        with tempfile.TemporaryDirectory() as folder:
            good, bad, other = (Path(folder) / name for name in ("good.dll", "bad.dll", "notes.txt"))
            good.write_bytes(binary_fixtures.pe([".text"]))
            bad.write_bytes(binary_fixtures.pe([".debug_info"]))
            other.write_bytes(b"text")
            tool = [sys.executable, "-B", str(ROOT / "tools" / "check_binaries.py")]
            self.assertEqual(subprocess.run(tool + [str(good)], check=False).returncode, 0)
            result = subprocess.run(tool + [str(good), str(bad), str(other)], check=False,
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 1)
            self.assertIn("bad.dll carries debug data", result.stderr)
            self.assertIn("notes.txt is neither", result.stderr)
            self.assertNotIn("good.dll", result.stderr)


if __name__ == "__main__":
    unittest.main()
