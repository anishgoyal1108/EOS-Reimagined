#!/usr/bin/env python3
"""Exercise the packaged CLI adapter against an isolated fake game, never a Steam library."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


def pe(payload):
    data = bytearray(4096)
    data[0:2] = b"MZ"
    data[0x3C:0x40] = (0x80).to_bytes(4, "little")
    data[0x80:0x84] = b"PE\0\0"
    data[0x84:0x86] = (0x8664).to_bytes(2, "little")
    return bytes(data) + payload


class manager_cli_workflow(unittest.TestCase):
    cli = None

    def command(self, *args, expected=0):
        result = subprocess.run(
            [str(self.cli), *map(str, args)], check=False, capture_output=True, text=True
        )
        self.assertEqual(result.returncode, expected, result.stderr + result.stdout)
        return json.loads(result.stdout)

    def install_and_launch(self, home, *args, expected=0):
        environment = {"HOME": str(home), "PATH": str(home / "bin"), "LANG": "C.UTF-8"}
        result = subprocess.run(
            [str(self.cli), "install-and-launch", *map(str, args), "--no-launch"],
            check=False, capture_output=True, text=True, env=environment,
        )
        self.assertEqual(result.returncode, expected, result.stderr + result.stdout)
        lines = [json.loads(line) for line in result.stdout.splitlines() if line]
        return {line["phase"]: line for line in lines}

    @unittest.skipIf(os.name == "nt", "the made-up Steam library is a Linux one")
    def test_install_and_launch_phases(self):
        with tempfile.TemporaryDirectory(prefix="eosr-manager-cli-") as temporary:
            home = Path(temporary)
            steam = home / ".local/share/Steam"
            apps = steam / "steamapps"
            game = apps / "common" / "Fixture"
            devices = apps / "compatdata" / "480" / "pfx" / "dosdevices"
            for directory in (game, devices, home / "bin"):
                directory.mkdir(parents=True)
            (devices / "z:").symlink_to("/")
            (apps / "libraryfolders.vdf").write_text(
                '"libraryfolders" { "0" { "path" "%s" } }' % steam)
            (apps / "appmanifest_480.acf").write_text(
                '"AppState" { "appid" "480" "name" "Fixture" "installdir" "Fixture" }')
            target = game / "EOSSDK-Win64-Shipping.dll"
            target.write_bytes(pe(b"original"))
            artifact = home / "EOSSDK-Win64-Shipping.dll"
            artifact.write_bytes(pe(b"reimagined"))

            missing = self.install_and_launch(home, "481", artifact, expected=2)
            self.assertEqual(list(missing), ["storage", "discover", "summary"])
            self.assertEqual(missing["summary"]["failed_phase"], "discover")
            self.assertEqual(target.read_bytes(), pe(b"original"))

            phases = ["storage", "discover", "target", "artifact", "instance", "runtime_path",
                      "install", "summary"]
            first = self.install_and_launch(home, "480", artifact, "Alice")
            self.assertEqual(list(first), phases)
            self.assertTrue(all(line["ok"] for line in first.values()))
            self.assertFalse(first["discover"]["reused_state"])
            self.assertFalse(first["instance"]["reused"])
            self.assertEqual(first["instance"]["slug"], "alice")
            self.assertEqual(first["install"]["action"], "install")
            self.assertFalse(first["summary"]["launched"])
            self.assertEqual(target.read_bytes(), pe(b"reimagined"))
            configuration = json.loads(
                (Path(first["instance"]["data_dir"]) / "eosr.json").read_text())
            self.assertEqual(configuration["trace_level"], "full")

            artifact.write_bytes(pe(b"reimagined again"))
            second = self.install_and_launch(home, "480", artifact, "Alice")
            self.assertEqual(list(second), phases)
            self.assertTrue(second["discover"]["reused_state"])
            self.assertTrue(second["instance"]["reused"])
            self.assertEqual(second["install"]["action"], "update")
            self.assertEqual(second["instance"]["data_dir"], first["instance"]["data_dir"])
            self.assertEqual(second["runtime_path"]["target_data_dir"],
                             first["runtime_path"]["target_data_dir"])
            self.assertEqual(target.read_bytes(), pe(b"reimagined again"))

            settings = Path(first["instance"]["data_dir"]) / "eosr.json"
            traced = self.install_and_launch(home, "480", artifact, "--trace", "errors")
            self.assertEqual(traced["instance"]["trace_level"], "errors")
            self.assertEqual(json.loads(settings.read_text())["trace_level"], "errors")
            state = json.loads(next(home.rglob("game.json")).read_text())
            self.assertEqual(state["instances"][0]["config_sha256"],
                             hashlib.sha256(settings.read_bytes()).hexdigest())
            kept = self.install_and_launch(home, "480", artifact)
            self.assertEqual(kept["instance"]["trace_level"], "errors")
            self.assertEqual(kept["instance"]["log_level"], "trace")
            self.assertEqual(json.loads(settings.read_text())["trace_level"], "errors")

            settings.write_text("{")
            unknown = self.install_and_launch(home, "480", artifact)
            self.assertNotIn("trace_level", unknown["instance"])
            refused = self.install_and_launch(home, "480", artifact, "--trace", "full", expected=2)
            self.assertFalse(refused["instance"]["ok"])
            self.assertEqual(settings.read_text(), "{")

    @unittest.skipIf(os.name == "nt", "folder modes do not refuse a removal there")
    def test_unfinished_cleanup_still_counts_as_installed(self):
        with tempfile.TemporaryDirectory(prefix="eosr-manager-cli-") as temporary:
            root = Path(temporary)
            for name in ("game", "state", "data", "journals"):
                (root / name).mkdir()
            target = root / "game" / "EOSSDK-Win64-Shipping.dll"
            target.write_bytes(pe(b"original"))
            artifacts = []
            for name in ("one", "two"):
                (root / name).mkdir()
                artifacts.append(root / name / "EOSSDK-Win64-Shipping.dll")
                artifacts[-1].write_bytes(pe(name.encode()))
            size = len(pe(b"one"))
            hashes = [hashlib.sha256(path.read_bytes()).hexdigest() for path in artifacts]
            record = root / "state" / "target.json"
            self.command(
                "install", "1" * 32, "fixture-one", target, artifacts[0], "windows", size,
                hashes[0], str(target) + ".eosr-original", root / "journals" / "journal.json",
                root / "game" / "eosr-bootstrap.json", record, root / "data",
            )
            (root / "journals").chmod(0o500)
            try:
                try:
                    (root / "journals" / "probe").touch()
                    self.skipTest("this user may write anywhere")
                except PermissionError:
                    pass
                updated = self.command("update", "2" * 32, "fixture-two", record, artifacts[1],
                                       "windows", size, hashes[1], root / "data")
                self.assertEqual(updated["code"], "cleanup_incomplete")
                recovered = self.command("recover", str(record) + ".update-" + "2" * 32 + ".json")
                self.assertEqual(recovered["code"], "cleanup_incomplete")
            finally:
                (root / "journals").chmod(0o700)
            self.assertEqual(target.read_bytes(), artifacts[1].read_bytes())

    @unittest.skipIf(os.name == "nt", "a link needs extra rights there")
    def test_target_typed_through_a_linked_folder(self):
        with tempfile.TemporaryDirectory(prefix="eosr-manager-cli-") as temporary:
            root = Path(temporary).resolve()
            for name in ("game", "release", "state", "data"):
                (root / name).mkdir()
            (root / "linked").symlink_to(root / "game", target_is_directory=True)
            target = root / "game" / "EOSSDK-Win64-Shipping.dll"
            target.write_bytes(pe(b"original"))
            typed = root / "linked" / target.name
            artifact = root / "release" / target.name
            artifact.write_bytes(pe(b"reimagined"))
            size = len(pe(b"reimagined"))
            digest = hashlib.sha256(artifact.read_bytes()).hexdigest()
            journal = Path(str(target) + ".eosr-journal.json")
            record = root / "state" / "target.json"

            def install(path, expected):
                return self.command(
                    "install", "1" * 32, "fixture-release", path, artifact, "windows", size, digest,
                    str(target) + ".eosr-original", journal, root / "game" / "eosr-bootstrap.json",
                    record, root / "data", expected=expected)

            link = root / "link.dll"
            link.symlink_to(target)
            self.assertEqual(install(link, 2)["code"], "target_unsafe")
            self.assertEqual(target.read_bytes(), pe(b"original"))
            self.assertEqual(install(root / "none.dll", 2)["code"], "target_missing")

            self.assertEqual(install(typed, 0)["code"], "installed")
            self.assertEqual(target.read_bytes(), pe(b"reimagined"))
            self.assertEqual(json.loads(record.read_text())["target_path"], str(target))
            status = self.command("status", typed, record, journal, "windows", artifact, size, digest)
            self.assertEqual(status["state"], "installed_current")
            self.assertEqual(self.command("restore", record)["code"], "restored")
            self.assertEqual(target.read_bytes(), pe(b"original"))

    def test_install_status_runs_bundle_and_restore(self):
        with tempfile.TemporaryDirectory(prefix="eosr-manager-cli-") as temporary:
            root = Path(temporary)
            game = root / "game"
            release = root / "release"
            state = root / "state"
            data = root / "instances" / "alice" / "data"
            for directory in (game, release, state, data):
                directory.mkdir(parents=True, exist_ok=True)
            original = pe(b"original")
            replacement = pe(b"reimagined")
            target = game / "EOSSDK-Win64-Shipping.dll"
            artifact = release / "EOSSDK-Win64-Shipping.dll"
            target.write_bytes(original)
            artifact.write_bytes(replacement)
            digest = hashlib.sha256(replacement).hexdigest()
            backup = Path(str(target) + ".eosr-original")
            journal = Path(str(target) + ".eosr-journal.json")
            descriptor = game / "eosr-bootstrap.json"
            record = state / "target.json"

            installed = self.command(
                "install", "11111111111111111111111111111111", "fixture-release",
                target, artifact, "windows", len(replacement), digest, backup, journal,
                descriptor, record, data,
            )
            self.assertEqual(installed["code"], "installed")
            self.assertEqual(target.read_bytes(), replacement)
            self.assertEqual(backup.read_bytes(), original)
            self.assertEqual(json.loads(descriptor.read_text())["data_dir"], str(data))

            status = self.command(
                "status", target, record, journal, "windows", artifact,
                len(replacement), digest,
            )
            self.assertEqual(status["state"], "installed_current")
            scan = self.command("target-scan", game)
            self.assertEqual(scan["targets"][0]["kind"], "windows_x86_64")
            self.assertTrue(scan["targets"][0]["recommended"])
            self.assertEqual(
                scan["targets"][0]["recommendation_evidence"],
                "only_safe_compatible_target",
            )

            traces = data / "traces"
            run = traces / "run-fixture"
            run.mkdir(parents=True)
            runtime = {
                "schema_version": 1,
                "emulator_build": "fixture-build",
                "created_utc": "2026-07-15T00:00:00Z",
                "run_id": "run-fixture",
                "instance_label": "alice",
                "os": {"name": "windows", "version": "10", "wine": "wine"},
                "config": {"trace_level": "lifecycle", "display_name": "Private Name"},
            }
            (run / "runtime.json").write_text(json.dumps(runtime))
            complete = json.dumps({
                "v": 1, "seq": 1, "t": 1, "pid": 2, "inst": "alice", "tid": "t#0",
                "kind": "meta", "event": "run_start",
            }) + "\n"
            (run / "trace.jsonl").write_bytes(complete.encode() + b'{"v":1')
            (run / "profile.key").write_text("never-share-this")
            indexed = self.command("runs", traces)
            self.assertEqual(indexed["runs"][0]["emulator_build"], "fixture-build")
            bundle = traces / "run-fixture-support"
            bundled = self.command(
                "bundle", run, bundle, "2026-07-15T00:01:00Z"
            )
            self.assertEqual(bundled["code"], "created")
            self.assertTrue(bundled["shareable"])
            summary = (bundle / "summary.json").read_text()
            self.assertNotIn("Private Name", summary)
            self.assertNotIn("never-share-this", summary)
            support_trace = (bundle / "trace.jsonl").read_text()
            self.assertNotIn("\n\n", support_trace)
            support_records = support_trace.splitlines()
            self.assertEqual(len(support_records), 1)
            support_record = json.loads(support_records[0])
            self.assertEqual(support_record["inst"], "instance#0")
            self.assertEqual(support_record["event"], "run_start")

            restored = self.command("restore", record)
            self.assertEqual(restored["code"], "restored")
            self.assertEqual(target.read_bytes(), original)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", required=True, type=Path)
    args, remaining = parser.parse_known_args()
    manager_cli_workflow.cli = args.cli.resolve()
    unittest.main(argv=[__file__, *remaining])


if __name__ == "__main__":
    main()
