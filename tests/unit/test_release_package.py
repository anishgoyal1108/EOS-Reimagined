#!/usr/bin/env python3

import importlib.util
import json
from pathlib import Path
import sys
import tarfile
import tempfile
import unittest
import warnings
import zipfile


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "package_release", ROOT / "tools" / "package_release.py"
)
package_release = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(package_release)

sys.path.insert(0, str(ROOT / "tests" / "unit"))
import binary_fixtures


class release_package_tests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.linux = self.root / "libEOSSDK-Linux-Shipping.so"
        self.windows = self.root / "EOSSDK-Win64-Shipping.dll"
        self.linux.write_bytes(b"linux-artifact")
        self.windows.write_bytes(b"windows-artifact")
        self.companions = []
        for name in ("eos-reimagined-companion", "eosr-companion", "EOSReimaginedCompanion.exe"):
            self.companions.append(self.root / name)
            self.companions[-1].write_bytes(name.encode("ascii"))
        self.version = "v0.1.0-alpha.1"
        self.revision = "0123456789abcdef0123456789abcdef01234567"

    def tearDown(self):
        self.tmp.cleanup()

    def build(self, output):
        return package_release.build_release(
            self.version, self.revision, self.linux, self.windows, self.companions, output
        )

    def test_version_and_revision_are_strict(self):
        with self.assertRaises(package_release.package_error):
            package_release.build_release(
                "0.1.0-alpha.1", self.revision, self.linux, self.windows, self.companions,
                self.root / "bad-version"
            )
        with self.assertRaises(package_release.package_error):
            package_release.build_release(
                self.version, "foundation", self.linux, self.windows, self.companions,
                self.root / "bad-revision"
            )
        with self.assertRaises(package_release.package_error):
            package_release.build_release(
                self.version + "\n", self.revision, self.linux, self.windows, self.companions,
                self.root / "newline-version"
            )

    def test_library_with_debug_data_is_refused(self):
        self.windows.write_bytes(binary_fixtures.pe([".text", ".debug_info"]))
        with self.assertRaisesRegex(package_release.package_error, "carries debug data"):
            self.build(self.root / "debug")

    def test_library_for_a_newer_linux_is_refused(self):
        self.linux.write_bytes(binary_fixtures.elf(["libc.so.6"], ["GLIBC_2.36"]))
        with self.assertRaisesRegex(package_release.package_error, "GLIBC_2.36"):
            self.build(self.root / "newer")

    def test_missing_companion_is_refused(self):
        for index, path in enumerate(self.companions):
            with self.subTest(name=path.name):
                before = path.read_bytes()
                path.unlink()
                with self.assertRaisesRegex(package_release.package_error, path.name):
                    self.build(self.root / ("missing-%d" % index))
                path.write_bytes(before)
        self.companions.pop()
        with self.assertRaisesRegex(package_release.package_error, "all 3 companion files"):
            self.build(self.root / "two")

    def test_unfit_companion_is_refused(self):
        damage = (
            (0, binary_fixtures.elf(["libc.so.6"], ["GLIBC_2.38"]), "GLIBC_2.38"),
            (1, binary_fixtures.elf(["libstdc++.so.6"], [], is_program=True), "needs libstdc"),
            (2, binary_fixtures.pe([".text", ".debug_info"]), "carries debug data"),
        )
        for index, data, reason in damage:
            with self.subTest(name=self.companions[index].name):
                before = self.companions[index].read_bytes()
                self.companions[index].write_bytes(data)
                with self.assertRaisesRegex(package_release.package_error, reason):
                    self.build(self.root / ("unfit-%d" % index))
                self.companions[index].write_bytes(before)

    def test_companions_lie_beside_the_archives(self):
        output = self.root / "dist"
        self.build(output)
        manifest = json.loads((output / "release-manifest.json").read_text())
        sums = (output / "SHA256SUMS.txt").read_text()
        for path, platform in zip(self.companions, ("linux", "linux", "windows")):
            self.assertEqual((output / path.name).read_bytes(), path.read_bytes())
            self.assertIn("%s  %s\n" % (package_release.sha256_file(path), path.name), sums)
            self.assertIn((path.name, platform),
                          [(asset["name"], asset["platform"]) for asset in manifest["assets"]])

    def test_release_without_a_companion_fails_verification(self):
        output = self.root / "dist"
        self.build(output)
        manifest = json.loads((output / "release-manifest.json").read_text())
        dropped = manifest["assets"].pop()["name"]
        (output / "release-manifest.json").write_text(json.dumps(manifest))
        lines = (output / "SHA256SUMS.txt").read_text().splitlines(True)
        (output / "SHA256SUMS.txt").write_text(
            "".join(line for line in lines if dropped not in line))
        with self.assertRaisesRegex(package_release.package_error, "companion files"):
            package_release.verify_release(output)

    def test_archives_are_complete_and_self_describing(self):
        output = self.root / "dist"
        self.build(output)
        package_release.verify_release(output)

        manifest = json.loads((output / "release-manifest.json").read_text())
        self.assertEqual(manifest["version"], self.version)
        self.assertEqual(manifest["commit"], self.revision)
        self.assertEqual(len(manifest["assets"]), 5)

        linux_name = "eos-reimagined-%s-linux-x86_64" % self.version
        with tarfile.open(output / (linux_name + ".tar.gz"), "r:gz") as archive:
            names = archive.getnames()
            self.assertIn(linux_name + "/libEOSSDK-Linux-Shipping.so", names)
            self.assertIn(linux_name + "/tools/alpha_runner.py", names)
            self.assertIn(linux_name + "/tools/inspect_game.py", names)
            self.assertIn(linux_name + "/licenses/monocypher-LICENSE.md", names)
            release = json.loads(archive.extractfile(linux_name + "/RELEASE.json").read())
            self.assertEqual(release["artifact"]["sha256"], package_release.sha256_file(self.linux))

        windows_name = "eos-reimagined-%s-windows-x86_64" % self.version
        with zipfile.ZipFile(output / (windows_name + ".zip")) as archive:
            names = archive.namelist()
            self.assertIn(windows_name + "/EOSSDK-Win64-Shipping.dll", names)
            self.assertFalse(any(name.startswith("/") or "../" in name for name in names))

        sums = (output / "SHA256SUMS.txt").read_text().splitlines()
        self.assertEqual(len(sums), 5)

    def test_same_inputs_produce_identical_packages(self):
        first = self.root / "first"
        second = self.root / "second"
        self.build(first)
        self.build(second)
        for name in (
            "eos-reimagined-%s-linux-x86_64.tar.gz" % self.version,
            "eos-reimagined-%s-windows-x86_64.zip" % self.version,
            "SHA256SUMS.txt",
            "release-manifest.json",
        ):
            self.assertEqual((first / name).read_bytes(), (second / name).read_bytes())

    def test_tampered_asset_fails_verification(self):
        output = self.root / "tampered"
        self.build(output)
        archive = output / ("eos-reimagined-%s-windows-x86_64.zip" % self.version)
        archive.write_bytes(archive.read_bytes() + b"tampered")
        with self.assertRaises(package_release.package_error):
            package_release.verify_release(output)

    def test_duplicate_archive_member_is_rejected(self):
        output = self.root / "duplicate"
        self.build(output)
        root = "eos-reimagined-%s-windows-x86_64" % self.version
        archive_path = output / (root + ".zip")
        with warnings.catch_warnings():
            warnings.simplefilter("ignore", UserWarning)
            with zipfile.ZipFile(archive_path, "a") as archive:
                archive.writestr(root + "/RELEASE.json", b"{}")
        manifest = json.loads((output / "release-manifest.json").read_text())
        with self.assertRaises(package_release.package_error):
            package_release._verify_zip(archive_path, root, manifest)


if __name__ == "__main__":
    unittest.main()
