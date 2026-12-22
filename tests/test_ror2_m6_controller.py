from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import pathlib
import struct
import tempfile
import unittest
import zlib
from unittest import mock

CONTROLLER_PATH = pathlib.Path(__file__).resolve().parents[1] / "tools" / "ror2_m6_controller.py"
SPEC = importlib.util.spec_from_file_location("ror2_m6_controller", CONTROLLER_PATH)
assert SPEC is not None and SPEC.loader is not None
controller = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(controller)


def digest(content: bytes) -> str:
    return hashlib.sha256(content).hexdigest().upper()


def png_chunk(chunk_type: bytes, content: bytes) -> bytes:
    crc = zlib.crc32(chunk_type + content) & 0xFFFFFFFF
    return struct.pack(">I", len(content)) + chunk_type + content + struct.pack(">I", crc)


def valid_png(width: int = 1280, height: int = 720) -> bytes:
    ihdr = struct.pack(">IIBBBBB", width, height, 1, 0, 0, 0, 0)
    row = b"\0" + bytes((width + 7) // 8)
    return (
        controller.PNG_SIGNATURE +
        png_chunk(b"IHDR", ihdr) +
        png_chunk(b"IDAT", zlib.compress(row * height)) +
        png_chunk(b"IEND", b"")
    )


class M6ControllerTests(unittest.TestCase):
    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = pathlib.Path(self.temporary.name).resolve()
        self.game = self.root / "game"
        self.sources = self.root / "sources"
        self.artifacts = self.root / "artifacts" / "m6-run"
        self.game.mkdir()
        self.sources.mkdir()
        self.artifacts.parent.mkdir()

        self.contents = {
            "genuine": b"test-genuine-sdk\0",
            "emulator": b"test-emulator-sdk\0",
            "release_emulator": b"test-release-emulator-sdk\0",
            "proxy": b"test-proxy-sdk\0",
            "launcher": b"test-launcher-executable\0",
            "asan_runtime": b"test-clang-asan-runtime\0",
        }
        (self.game / controller.GAME_EXE).write_bytes(b"test game executable")
        self.sdk_directory = self.game / controller.SDK_RELATIVE_DIRECTORY
        self.sdk_directory.mkdir(parents=True)
        (self.sdk_directory / controller.ACTIVE_SDK).write_bytes(self.contents["genuine"])
        self.launcher = self.sources / "ror2_instance_launcher.exe"
        self.proxy = self.sources / "proxy.dll"
        self.emulator = self.sources / "emulator.dll"
        self.release_emulator = self.sources / "release-emulator.dll"
        self.asan_runtime = self.sources / controller.ASAN_RUNTIME
        self.launcher.write_bytes(self.contents["launcher"])
        self.proxy.write_bytes(self.contents["proxy"])
        self.emulator.write_bytes(self.contents["emulator"])
        self.release_emulator.write_bytes(self.contents["release_emulator"])
        self.asan_runtime.write_bytes(self.contents["asan_runtime"])

        self.hash_patch = mock.patch.multiple(
            controller,
            EXPECTED_GENUINE_SHA256=digest(self.contents["genuine"]),
            EXPECTED_EMULATOR_SHA256=digest(self.contents["emulator"]),
            EXPECTED_RELEASE_EMULATOR_SHA256=digest(
                self.contents["release_emulator"]),
            EXPECTED_PROXY_SHA256=digest(self.contents["proxy"]),
            EXPECTED_LAUNCHER_SHA256=digest(self.contents["launcher"]),
            EXPECTED_LAUNCHER_BYTE_COUNT=len(self.contents["launcher"]),
            EXPECTED_ASAN_RUNTIME_SHA256=digest(self.contents["asan_runtime"]),
        )
        self.hash_patch.start()
        self.addCleanup(self.hash_patch.stop)
        self.windows_patch = mock.patch.object(controller, "require_windows", return_value=None)
        self.windows_patch.start()
        self.addCleanup(self.windows_patch.stop)
        self.process_patch = mock.patch.object(
            controller, "running_blocked_processes", return_value=[])
        self.process_patch.start()
        self.addCleanup(self.process_patch.stop)

    def prepare_args(self, **extra: object) -> argparse.Namespace:
        values: dict[str, object] = dict(
            artifact_root=str(self.artifacts),
            game_dir=str(self.game),
            launcher=str(self.launcher),
            proxy=str(self.proxy),
            emulator=str(self.emulator),
            execution_profile=controller.ASAN_EXECUTION_PROFILE,
            asan_runtime=str(self.asan_runtime),
            run_label="m6-test-run",
            host_instance="host-role",
            client_instance="client-role",
            host_display="M6 Host",
            client_display="M6 Client",
            discovery_first=55789,
            discovery_last=55798,
            client_delay_ms=25,
            game_args=controller.DEFAULT_GAME_ARGS,
        )
        values.update(extra)
        return argparse.Namespace(**values)

    def root_args(self, **extra: object) -> argparse.Namespace:
        values: dict[str, object] = {
            "artifact_root": str(self.artifacts),
            "game_dir": str(self.game),
        }
        values.update(extra)
        return argparse.Namespace(**values)

    def prepare(self, **extra: object) -> dict[str, object]:
        return controller.command_prepare(self.prepare_args(**extra))

    def prepare_release(self, **extra: object) -> dict[str, object]:
        values: dict[str, object] = {
            "execution_profile": controller.RELEASE_EXECUTION_PROFILE,
            "emulator": str(self.release_emulator),
            "asan_runtime": None,
        }
        values.update(extra)
        return self.prepare(**values)

    def state(self) -> dict[str, object]:
        return json.loads((self.artifacts / controller.STATE_NAME).read_text(encoding="utf-8"))

    def write_resealed_state(self, state: dict[str, object]) -> None:
        state["integrity_sha256"] = controller._state_integrity_sha256(state)
        (self.artifacts / controller.STATE_NAME).write_text(
            json.dumps(state, indent=2, sort_keys=True) + "\n", encoding="utf-8")

    def workspace_snapshot(self) -> dict[str, tuple[int, int, str]]:
        result: dict[str, tuple[int, int, str]] = {}
        for path in self.artifacts.rglob("*"):
            if path.is_file():
                relative = path.relative_to(self.artifacts).as_posix()
                result[relative] = (
                    path.stat().st_size,
                    path.stat().st_mtime_ns,
                    controller.sha256_file(path),
                )
        return result

    def write_launch_evidence(self, host_pid: int = 1001,
                              client_pid: int = 1002) -> None:
        paths = controller.artifact_paths(self.artifacts)
        paths["launch_manifest"].write_text(
            "schema_version=2\n"
            "status=launched\n"
            "mode=emulator_proxy_dual_direct\n"
            "utc_unix_ms=123456789\n"
            f"host_pid={host_pid}\n"
            f"client_pid={client_pid}\n"
            "detector_contract=asan_dynamic_native_log_v1\n"
            f"asan_runtime_path={controller.game_paths(self.game)['asan_runtime']}\n"
            "host_asan_runtime_loaded=1\n"
            "client_asan_runtime_loaded=1\n"
            f"host_asan_exit_marker={paths['host_asan_exit_marker']}\n"
            f"client_asan_exit_marker={paths['client_asan_exit_marker']}\n"
            f"host_asan_log_prefix={controller.asan_log_prefix(self.artifacts, 'host')}\n"
            f"client_asan_log_prefix={controller.asan_log_prefix(self.artifacts, 'client')}\n"
            f"host_asan_options={controller.build_asan_options(controller.asan_log_prefix(self.artifacts, 'host'))}\n"
            f"client_asan_options={controller.build_asan_options(controller.asan_log_prefix(self.artifacts, 'client'))}\n"
            f"host_process_image={self.game / controller.GAME_EXE}\n"
            f"client_process_image={self.game / controller.GAME_EXE}\n"
            "process_exit_monitor=launcher_retained_process_handles\n",
            encoding="utf-8")
        for role, pid in (("host", host_pid), ("client", client_pid)):
            prefix = controller.asan_log_prefix(self.artifacts, role)
            native_log = prefix.parent / f"asan.{pid}"
            native_log.write_text(
                f"=={pid}==AddressSanitizer Init done\n", encoding="utf-8")
            paths[f"{role}_asan_exit_marker"].write_text(
                "schema_version=2\n"
                "status=clean_exit\n"
                f"role={role}\n"
                f"pid={pid}\n"
                "exit_code=0\n"
                "utc_unix_ms=123456999\n"
                "detector_contract=asan_dynamic_native_log_v1\n"
                "process_exit_observed=1\n"
                "process_handle_retained_until_exit=1\n"
                f"asan_runtime_path={controller.game_paths(self.game)['asan_runtime']}\n"
                f"asan_log_prefix={prefix}\n"
                f"asan_log_file=asan.{pid}\n"
                f"asan_log_path={native_log}\n"
                f"asan_log_size_bytes={native_log.stat().st_size}\n"
                "asan_init_marker_count=1\n"
                "asan_finding_marker_count=0\n"
                f"asan_options={controller.build_asan_options(prefix)}\n",
                encoding="utf-8")

    def write_release_launch_evidence(self, host_pid: int = 2001,
                                      client_pid: int = 2002) -> None:
        paths = controller.artifact_paths(self.artifacts)
        game_exe = self.game / controller.GAME_EXE
        paths["launch_manifest"].write_text(
            "schema_version=3\n"
            "status=launched\n"
            "mode=emulator_proxy_dual_direct_release\n"
            "utc_unix_ms=123456789\n"
            f"host_pid={host_pid}\n"
            f"client_pid={client_pid}\n"
            "execution_profile=release_uninstrumented_v1\n"
            "detector_contract=none\n"
            "memory_safety_contract=external_process_resource_sampling_v1\n"
            "asan_runtime_required=0\n"
            "asan_options_injected=0\n"
            "host_asan_dynamic_runtime_loaded=0\n"
            "client_asan_dynamic_runtime_loaded=0\n"
            f"host_process_exit_marker={paths['host_process_exit_marker']}\n"
            f"client_process_exit_marker={paths['client_process_exit_marker']}\n"
            f"host_process_image={game_exe}\n"
            f"client_process_image={game_exe}\n"
            "process_exit_monitor=launcher_retained_process_handles\n",
            encoding="utf-8")
        for role, pid in (("host", host_pid), ("client", client_pid)):
            paths[f"{role}_process_exit_marker"].write_text(
                "schema_version=3\n"
                "status=zero_exit\n"
                f"role={role}\n"
                f"pid={pid}\n"
                "exit_code=0\n"
                "utc_unix_ms=123456999\n"
                "execution_profile=release_uninstrumented_v1\n"
                "detector_contract=none\n"
                "memory_safety_contract=external_process_resource_sampling_v1\n"
                "process_exit_observed=1\n"
                "process_handle_retained_until_exit=1\n"
                "process_image_verified_at_launch=1\n"
                "asan_dynamic_runtime_loaded=0\n"
                "asan_options_injected=0\n"
                f"process_image={game_exe}\n",
                encoding="utf-8")

    def test_prepare_builds_bound_isolated_launcher_workspace_and_is_idempotent(self) -> None:
        result = self.prepare()
        self.assertTrue(result["ok"])
        self.assertEqual(result["status"], "prepared")
        directories = controller.artifact_dirs(self.artifacts)
        for path in directories.values():
            self.assertTrue(path.is_dir())
        self.assertNotEqual(directories["host_profile"], directories["client_profile"])
        self.assertNotEqual(directories["host_run"], directories["client_run"])
        self.assertNotEqual(directories["host_logs"], directories["client_logs"])

        paths = controller.artifact_paths(self.artifacts)
        ini = controller.parse_ini(paths["launcher_ini"], "test INI")
        self.assertEqual(ini["mode"], "emulator_proxy_dual_direct")
        self.assertEqual(pathlib.Path(ini["game_exe"]), self.game / controller.GAME_EXE)
        self.assertEqual(ini["steam_exe"], ini["game_exe"])
        self.assertEqual(ini["run_id"], "m6-test-run")
        self.assertEqual(ini["host_instance"], "host-role")
        self.assertEqual(ini["client_instance"], "client-role")
        self.assertNotEqual(ini["host_data_dir"], ini["client_data_dir"])
        self.assertNotEqual(ini["host_config"], ini["client_config"])
        self.assertNotEqual(ini["host_run_dir"], ini["client_run_dir"])
        for role in ("host", "client"):
            config = json.loads(paths[f"{role}_config"].read_text(encoding="utf-8"))
            self.assertEqual(config["trace_level"], "lifecycle")
        for output in controller.FRESH_OUTPUT_KEYS:
            self.assertFalse(paths[output].exists())
        self.assertEqual(
            controller.sha256_file(paths["launcher"]), digest(self.contents["launcher"]))

        plan = json.loads(paths["capture_plan"].read_text(encoding="utf-8"))
        contract = plan["launcher_contract"]
        self.assertEqual(contract["launcher_binary"], {
            "sha256": digest(self.contents["launcher"]),
            "byte_count": len(self.contents["launcher"]),
        })
        self.assertEqual(contract["proxy_trace_scope"],
                         "complete_api_stream_with_tick_order")
        self.assertEqual(contract["proxy_record_append"], "immediate_complete_writefile")
        self.assertEqual(contract["proxy_ordinary_hard_flush"], "shared_bounded_cadence")
        self.assertEqual(contract["proxy_hard_flush_interval_ms"], 1000)
        self.assertEqual(contract["proxy_immediate_hard_flush_boundaries"], [
            "EOS_Initialize",
            "genuine_dll_load_or_proxy_error",
            "EOS_Platform_Release_call_and_return",
            "EOS_Shutdown_call_and_return",
        ])
        self.assertEqual(contract["emulator_trace_level"], "lifecycle")
        self.assertEqual(contract["crossplay_backend"], "EOS")
        self.assertTrue(contract["crossplay_forced"])
        self.assertEqual(contract["exact_crossplay_argument"], "--enableCrossplay")
        self.assertEqual(
            contract["rejected_crossplay_override_arguments"],
            ["--enableCrossplay", "--disableCrossplay"])
        self.assertEqual(contract["secondary_monitor"], 2)
        self.assertTrue(contract["secondary_monitor_enforced_by_launcher_mode"])
        self.assertEqual(contract["monitor_argument"], "-monitor 2")
        self.assertEqual(contract["rejected_monitor_override_argument"], "-monitor")
        self.assertEqual(contract["rejected_window_override_arguments"], [
            "-screen-fullscreen", "-screen-width", "-screen-height",
        ])
        self.assertEqual(contract["configured_game_arguments"], "")
        self.assertEqual(contract["owned_game_arguments"], controller.OWNED_GAME_ARGS)
        self.assertEqual(contract["effective_game_argument_construction"], {
            "configured_processing": (
                "CommandLineToArgvW_then_windows_safe_argv_reserialization"),
            "owned_tail": controller.OWNED_GAME_ARGS,
        })
        self.assertEqual(
            contract["owned_argument_override_matching"],
            "complete_token_case_insensitive")
        self.assertEqual(
            contract["windowed_game_arguments"],
            controller.OWNED_GAME_ARGS)
        self.assertEqual(contract["dpi_awareness"], "PerMonitorV2_required")
        self.assertEqual(
            contract["secondary_monitor_requirement"],
            "exactly_one_enabled_non_primary")
        self.assertEqual(contract["window_maintenance"], {
            "activation": "non_activating",
            "positioning": "synchronous",
            "outer_size": "dpi_aware_for_exact_1280x720_client",
            "exact_match_fast_path": "read_only_no_window_messages",
        })
        self.assertEqual(contract["final_window_verification"], {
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
        })
        self.assertEqual(contract["failed_launch_manifest"], {
            "schema_version": 2,
            "field_set": [
                "schema_version", "status", "mode", "utc_unix_ms",
                "host_pid", "client_pid", "error",
            ],
            "prelaunch_pids": "both_zero",
            "post_creation_geometry_failure_pids": (
                "both_distinct_launcher_owned_uint32_process_ids"),
            "semantic_claim": "diagnostic_only",
        })
        self.assertEqual(contract["ui_capture_client_size"], {
            "width": 1280,
            "height": 720,
        })
        self.assertEqual(pathlib.Path(contract["ui_screenshot_directory"]),
                         directories["ui"])
        self.assertEqual(contract["ui_screenshot_name_pattern"],
                         controller.UI_SCREENSHOT_RE.pattern)
        self.assertEqual(contract["ui_screenshot_validation"], {
            "media_type": "image/png",
            "png_signature_required": True,
            "first_chunk": "13_byte_IHDR",
            "all_chunk_crc_required": True,
            "exact_pixel_dimensions": {"width": 1280, "height": 720},
            "max_file_bytes": controller.UI_SCREENSHOT_MAX_FILE_BYTES,
            "max_file_count": controller.UI_SCREENSHOT_MAX_COUNT,
            "max_aggregate_bytes": controller.UI_SCREENSHOT_MAX_TOTAL_BYTES,
            "validation_scope": "png_structure_crc_and_dimensions_only",
            "semantic_state_claim": "none",
        })
        self.assertEqual(contract["role_window_captions"], {
            "host": "Risk of Rain 2 [HOST]",
            "client": "Risk of Rain 2 [CLIENT]",
        })
        self.assertEqual(contract["dual_window_placement"], {
            "monitor": 2,
            "host": "left",
            "client": "right",
            "overlap_allowed_but_focused_target_must_be_unoccluded": True,
            "captions_and_placement_reapplied_after_startup_settle": True,
            "pid_targeted_control_focuses_selected_role": True,
        })
        self.assertEqual(contract["shared_proxy_run_label"], "m6-test-run")
        self.assertIn("launcher_memory_only", contract["proxy_identity_key"])
        detector = contract["asan_detector"]
        self.assertEqual(detector["instrumented_emulator_sha256"],
                         digest(self.contents["emulator"]))
        self.assertEqual(detector["runtime_sha256"],
                         digest(self.contents["asan_runtime"]))
        self.assertEqual(pathlib.Path(detector["runtime_path"]),
                         controller.game_paths(self.game)["asan_runtime"])
        self.assertEqual(detector["host_options"], controller.build_asan_options(
            controller.asan_log_prefix(self.artifacts, "host")))
        self.assertFalse(detector["preexisting_runtime"]["present"])
        rendered_control = (
            paths["launcher_ini"].read_text(encoding="utf-8") +
            paths["capture_plan"].read_text(encoding="utf-8") +
            (self.artifacts / controller.STATE_NAME).read_text(encoding="utf-8"))
        self.assertNotIn("EOS_TRACE_PROXY_IDENTITY_KEY=", rendered_control)

        self.assertNotIn("game_args=", paths["launcher_ini"].read_text(encoding="utf-8"))

        before = self.workspace_snapshot()
        repeated = self.prepare()
        self.assertTrue(repeated["already_prepared"])
        self.assertEqual(before, self.workspace_snapshot())

        status = controller.command_status(self.root_args(expect="prepared"))
        self.assertTrue(status["ok"])
        self.assertEqual(status["phase"], "prepared")
        self.assertEqual(before, self.workspace_snapshot(), "status must be read-only")

    def test_prepare_records_configured_arguments_separately_from_launcher_owned_args(
            self) -> None:
        self.prepare(game_args="-popupwindow -force-d3d11")
        paths = controller.artifact_paths(self.artifacts)
        ini = controller.parse_ini(paths["launcher_ini"], "test INI")
        self.assertEqual(ini["game_args"], "-popupwindow -force-d3d11")
        plan = json.loads(paths["capture_plan"].read_text(encoding="utf-8"))
        contract = plan["launcher_contract"]
        self.assertEqual(
            contract["configured_game_arguments"], "-popupwindow -force-d3d11")
        self.assertEqual(contract["owned_game_arguments"], controller.OWNED_GAME_ARGS)
        self.assertEqual(contract["effective_game_argument_construction"], {
            "configured_processing": (
                "CommandLineToArgvW_then_windows_safe_argv_reserialization"),
            "owned_tail": controller.OWNED_GAME_ARGS,
        })

    def test_deploy_and_restore_are_verified_preserve_recovery_and_are_idempotent(self) -> None:
        self.prepare()
        deployed = controller.command_deploy(self.root_args())
        self.assertTrue(deployed["ok"])
        self.assertFalse(deployed["already_deployed"])
        game_paths = controller.game_paths(self.game)
        recovery = controller.artifact_paths(self.artifacts)["recovery_sdk"]
        self.assertEqual(game_paths["active_sdk"].read_bytes(), self.contents["proxy"])
        self.assertEqual(game_paths["renamed_emulator"].read_bytes(), self.contents["emulator"])
        self.assertEqual(game_paths["asan_runtime"].read_bytes(),
                         self.contents["asan_runtime"])
        self.assertEqual(recovery.read_bytes(), self.contents["genuine"])

        state_before_repeat = (self.artifacts / controller.STATE_NAME).read_bytes()
        repeated_deploy = controller.command_deploy(self.root_args())
        self.assertTrue(repeated_deploy["already_deployed"])
        self.assertEqual(state_before_repeat, (self.artifacts / controller.STATE_NAME).read_bytes())

        restored = controller.command_restore(self.root_args())
        self.assertTrue(restored["ok"])
        self.assertFalse(restored["already_restored"])
        self.assertEqual(game_paths["active_sdk"].read_bytes(), self.contents["genuine"])
        self.assertFalse(game_paths["renamed_emulator"].exists())
        self.assertFalse(game_paths["asan_runtime"].exists())
        self.assertEqual(recovery.read_bytes(), self.contents["genuine"])

        state_before_restore_repeat = (self.artifacts / controller.STATE_NAME).read_bytes()
        repeated_restore = controller.command_restore(self.root_args())
        self.assertTrue(repeated_restore["already_restored"])
        self.assertEqual(
            state_before_restore_repeat, (self.artifacts / controller.STATE_NAME).read_bytes())

    def test_restore_recovers_when_only_the_deployed_runtime_remains(self) -> None:
        self.prepare()
        controller.command_deploy(self.root_args())
        game_paths = controller.game_paths(self.game)

        # Model a safe partial rollback: the official SDK is already active and the renamed
        # emulator is gone, but the run-owned ASan runtime still needs to be removed.
        game_paths["active_sdk"].write_bytes(self.contents["genuine"])
        game_paths["renamed_emulator"].unlink()
        self.assertEqual(
            game_paths["asan_runtime"].read_bytes(), self.contents["asan_runtime"])

        restored = controller.command_restore(self.root_args())
        self.assertTrue(restored["ok"])
        self.assertEqual(restored["status"], "restored")
        self.assertFalse(game_paths["asan_runtime"].exists())
        self.assertEqual(game_paths["active_sdk"].read_bytes(), self.contents["genuine"])

    def test_preexisting_asan_runtime_is_preserved_and_restored_byte_for_byte(self) -> None:
        original = b"pre-existing vendor runtime\0with distinct bytes"
        game_runtime = controller.game_paths(self.game)["asan_runtime"]
        game_runtime.write_bytes(original)

        self.prepare()
        paths = controller.artifact_paths(self.artifacts)
        baseline = self.state()["preexisting_asan_runtime"]
        self.assertEqual(baseline, {
            "present": True,
            "sha256": digest(original),
            "byte_count": len(original),
        })
        self.assertEqual(paths["recovery_asan_runtime"].read_bytes(), original)

        controller.command_deploy(self.root_args())
        self.assertEqual(game_runtime.read_bytes(), self.contents["asan_runtime"])
        self.assertEqual(paths["recovery_asan_runtime"].read_bytes(), original)
        controller.command_restore(self.root_args())
        self.assertEqual(game_runtime.read_bytes(), original)
        self.assertEqual(paths["recovery_asan_runtime"].read_bytes(), original)

    def test_failed_deploy_restores_preexisting_asan_runtime_baseline(self) -> None:
        original = b"pre-existing detector-adjacent runtime"
        game_runtime = controller.game_paths(self.game)["asan_runtime"]
        game_runtime.write_bytes(original)
        self.prepare()
        real_copy = controller.atomic_copy_verified
        active = controller.game_paths(self.game)["active_sdk"]

        def fail_proxy(source: pathlib.Path, destination: pathlib.Path, expected: str) -> None:
            if source == self.proxy and destination == active:
                raise OSError("injected proxy replacement failure")
            real_copy(source, destination, expected)

        with mock.patch.object(controller, "atomic_copy_verified", side_effect=fail_proxy):
            with self.assertRaisesRegex(controller.M6Error, "rolled back"):
                controller.command_deploy(self.root_args())
        self.assertEqual(game_runtime.read_bytes(), original)
        self.assertFalse(controller.game_paths(self.game)["renamed_emulator"].exists())
        self.assertEqual(self.state()["status"], "prepared")

    def test_restore_rejects_an_unknown_asan_runtime_without_mutating_sdk(self) -> None:
        self.prepare()
        controller.command_deploy(self.root_args())
        game = controller.game_paths(self.game)
        game["asan_runtime"].write_bytes(b"untrusted runtime replacement")
        with self.assertRaisesRegex(controller.M6Error, "neither the pinned detector"):
            controller.command_restore(self.root_args())
        self.assertEqual(game["active_sdk"].read_bytes(), self.contents["proxy"])
        self.assertEqual(game["renamed_emulator"].read_bytes(), self.contents["emulator"])

    def test_absent_runtime_baseline_does_not_accept_a_non_file_as_absent(self) -> None:
        self.prepare()
        runtime = controller.game_paths(self.game)["asan_runtime"]
        runtime.mkdir()
        status = controller.command_status(self.root_args(expect="prepared"))
        self.assertFalse(status["ok"])
        self.assertIn("asan_runtime", status["unsafe_paths"])
        with self.assertRaisesRegex(controller.M6Error, "clean genuine baseline"):
            controller.command_deploy(self.root_args())

    def test_deploy_requires_fresh_detector_directories(self) -> None:
        self.prepare()
        stale = controller.artifact_dirs(self.artifacts)["host_detector"] / "asan.123"
        stale.write_text("stale", encoding="utf-8")
        with self.assertRaisesRegex(controller.M6Error, "host detector directory is not fresh"):
            controller.command_deploy(self.root_args())
        self.assertEqual(
            controller.game_paths(self.game)["active_sdk"].read_bytes(),
            self.contents["genuine"])

    def test_deploy_and_restore_refuse_while_game_or_launcher_process_runs(self) -> None:
        self.prepare()
        blocked = [{"name": controller.GAME_EXE, "pid": 1234}]
        with mock.patch.object(controller, "running_blocked_processes", return_value=blocked):
            with self.assertRaisesRegex(controller.M6Error, "PID 1234"):
                controller.command_deploy(self.root_args())
        self.assertEqual(
            controller.game_paths(self.game)["active_sdk"].read_bytes(),
            self.contents["genuine"])
        self.assertFalse(controller.artifact_paths(self.artifacts)["recovery_sdk"].exists())

        controller.command_deploy(self.root_args())
        launcher = [{"name": "ror2_instance_launcher.exe", "pid": 4321}]
        with mock.patch.object(controller, "running_blocked_processes", return_value=launcher):
            with self.assertRaisesRegex(controller.M6Error, "PID 4321"):
                controller.command_restore(self.root_args())
        self.assertEqual(
            controller.game_paths(self.game)["active_sdk"].read_bytes(),
            self.contents["proxy"])

    def test_prepare_rejects_a_stale_renamed_emulator(self) -> None:
        controller.game_paths(self.game)["renamed_emulator"].write_bytes(
            self.contents["emulator"])
        with self.assertRaisesRegex(controller.M6Error, "already exists"):
            self.prepare()
        self.assertFalse(self.artifacts.exists())

    def test_bound_artifact_or_source_tampering_fails_before_game_mutation(self) -> None:
        self.prepare()
        ini = controller.artifact_paths(self.artifacts)["launcher_ini"]
        ini.write_text(ini.read_text(encoding="utf-8") + "# tampered\n", encoding="utf-8")
        with self.assertRaisesRegex(controller.M6Error, "bound artifact changed"):
            controller.command_deploy(self.root_args())
        self.assertEqual(
            controller.game_paths(self.game)["active_sdk"].read_bytes(),
            self.contents["genuine"])

        # A fresh tree proves source pins are independently rechecked.
        other = self.root / "artifacts" / "source-tamper"
        args = self.prepare_args()
        args.artifact_root = str(other)
        controller.command_prepare(args)
        self.proxy.write_bytes(b"changed proxy")
        deploy_args = argparse.Namespace(artifact_root=str(other), game_dir=str(self.game))
        with self.assertRaisesRegex(controller.M6Error, "proxy source SHA-256 mismatch"):
            controller.command_deploy(deploy_args)
        self.assertEqual(
            controller.game_paths(self.game)["active_sdk"].read_bytes(),
            self.contents["genuine"])

    def test_resealed_state_still_cannot_redirect_game_or_workspace_paths(self) -> None:
        self.prepare()
        original = self.state()
        state = json.loads(json.dumps(original))
        state["game_paths"]["renamed_emulator"] = str(self.game / "unrelated.dll")
        self.write_resealed_state(state)
        with self.assertRaisesRegex(controller.M6Error, "exact pinned basenames"):
            controller.command_deploy(self.root_args())

        state = json.loads(json.dumps(original))
        state["artifact_paths"]["recovery_sdk"] = str(self.root / "outside-recovery.dll")
        self.write_resealed_state(state)
        with self.assertRaisesRegex(controller.M6Error, "fixed layout"):
            controller.command_deploy(self.root_args())
        self.assertEqual(
            controller.game_paths(self.game)["active_sdk"].read_bytes(),
            self.contents["genuine"])

    def test_failed_proxy_install_rolls_back_to_verified_genuine_layout(self) -> None:
        self.prepare()
        real_copy = controller.atomic_copy_verified
        active = controller.game_paths(self.game)["active_sdk"]

        def fail_proxy(source: pathlib.Path, destination: pathlib.Path, expected: str) -> None:
            if source == self.proxy and destination == active:
                raise OSError("injected proxy replacement failure")
            real_copy(source, destination, expected)

        with mock.patch.object(controller, "atomic_copy_verified", side_effect=fail_proxy):
            with self.assertRaisesRegex(controller.M6Error, "rolled back"):
                controller.command_deploy(self.root_args())
        self.assertEqual(active.read_bytes(), self.contents["genuine"])
        self.assertFalse(controller.game_paths(self.game)["renamed_emulator"].exists())
        self.assertFalse(controller.game_paths(self.game)["asan_runtime"].exists())
        self.assertEqual(
            controller.artifact_paths(self.artifacts)["recovery_sdk"].read_bytes(),
            self.contents["genuine"])
        self.assertEqual(self.state()["status"], "prepared")

    def test_ui_allowlist_validates_and_hashes_only_1280x720_png_structure(self) -> None:
        self.prepare()
        screenshot_bytes = valid_png()
        screenshot_path = (
            controller.artifact_dirs(self.artifacts)["ui"] /
            "host-0001-main-menu.png")
        screenshot_path.write_bytes(screenshot_bytes)

        artifacts, _ = controller._allowlisted_artifacts(self.artifacts)
        screenshot = next(
            item for item in artifacts
            if item["relative_path"] == "ui/host-0001-main-menu.png")
        self.assertEqual(screenshot["byte_count"], len(screenshot_bytes))
        self.assertEqual(screenshot["sha256"], digest(screenshot_bytes))
        self.assertEqual(screenshot["media_type"], "image/png")
        self.assertEqual(screenshot["pixel_dimensions"], {
            "width": 1280,
            "height": 720,
        })
        self.assertEqual(
            screenshot["validation_scope"],
            "png_structure_crc_and_dimensions_only")
        self.assertEqual(screenshot["semantic_state_claim"], "none")

    def test_ui_allowlist_rejects_unexpected_malformed_tampered_or_wrong_size_entries(
            self) -> None:
        self.prepare()
        ui = controller.artifact_dirs(self.artifacts)["ui"]
        screenshot = valid_png()

        unexpected = ui / "host-0001-main-menu.jpg"
        unexpected.write_bytes(screenshot)
        with self.assertRaisesRegex(controller.M6Error, "unexpected UI evidence filename"):
            controller._allowlisted_artifacts(self.artifacts)
        unexpected.unlink()

        nested = ui / "nested"
        nested.mkdir()
        with self.assertRaisesRegex(controller.M6Error, "only regular screenshot files"):
            controller._allowlisted_artifacts(self.artifacts)
        nested.rmdir()

        tampered = bytearray(screenshot)
        tampered[20] ^= 0x01
        tampered_idat = bytearray(screenshot)
        tampered_idat[screenshot.index(b"IDAT") + 4] ^= 0x01
        cases = [
            (b"not a PNG", "invalid PNG signature"),
            (screenshot[:24], "truncated PNG chunk"),
            (bytes(tampered), "PNG IHDR CRC mismatch"),
            (bytes(tampered_idat), "PNG IDAT CRC mismatch"),
            (screenshot[:-12], "no PNG IEND"),
            (valid_png(width=1279), "exactly 1280x720"),
            (valid_png(height=719), "exactly 1280x720"),
        ]
        candidate = ui / "host-0001-main-menu.png"
        for content, message in cases:
            with self.subTest(message=message):
                candidate.write_bytes(content)
                with self.assertRaisesRegex(controller.M6Error, message):
                    controller._allowlisted_artifacts(self.artifacts)
        candidate.unlink()

    def test_ui_allowlist_enforces_file_count_and_aggregate_bounds(self) -> None:
        self.prepare()
        ui = controller.artifact_dirs(self.artifacts)["ui"]
        screenshot = valid_png()
        first = ui / "host-0001-state.png"
        second = ui / "client-0001-state.png"
        third = ui / "host-0002-state.png"
        first.write_bytes(screenshot)

        with mock.patch.object(
                controller, "UI_SCREENSHOT_MAX_FILE_BYTES", len(screenshot)):
            controller._allowlisted_artifacts(self.artifacts)
        with mock.patch.object(
                controller, "UI_SCREENSHOT_MAX_FILE_BYTES", len(screenshot) - 1):
            with self.assertRaisesRegex(controller.M6Error, "screenshot exceeds"):
                controller._allowlisted_artifacts(self.artifacts)

        second.write_bytes(screenshot)
        with mock.patch.object(controller, "UI_SCREENSHOT_MAX_COUNT", 2):
            controller._allowlisted_artifacts(self.artifacts)
            third.write_bytes(screenshot)
            with self.assertRaisesRegex(controller.M6Error, "exceeds 2 screenshots"):
                controller._allowlisted_artifacts(self.artifacts)
        third.unlink()

        exact_total = len(screenshot) * 2
        with mock.patch.object(
                controller, "UI_SCREENSHOT_MAX_TOTAL_BYTES", exact_total):
            controller._allowlisted_artifacts(self.artifacts)
        with mock.patch.object(
                controller, "UI_SCREENSHOT_MAX_TOTAL_BYTES", exact_total - 1):
            with self.assertRaisesRegex(controller.M6Error, "aggregate bytes"):
                controller._allowlisted_artifacts(self.artifacts)

    def test_allowlist_rejects_unexpected_run_and_detector_files(self) -> None:
        self.prepare()
        directories = controller.artifact_dirs(self.artifacts)
        unexpected_run = directories["host_run"] / "notes.txt"
        unexpected_run.write_text("not evidence", encoding="utf-8")
        with self.assertRaisesRegex(controller.M6Error, "unexpected host run"):
            controller._allowlisted_artifacts(self.artifacts)
        unexpected_run.unlink()

        unexpected_detector = directories["client_detector"] / "asan.log"
        unexpected_detector.write_text("not pid-bound", encoding="utf-8")
        with self.assertRaisesRegex(controller.M6Error, "unexpected client detector"):
            controller._allowlisted_artifacts(self.artifacts)
        unexpected_detector.unlink()

        (directories["host_detector"] / "asan.1001").write_text("first", encoding="utf-8")
        (directories["host_detector"] / "asan.1002").write_text("second", encoding="utf-8")
        with self.assertRaisesRegex(controller.M6Error, "multiple ASan logs"):
            controller._allowlisted_artifacts(self.artifacts)

    def test_allowlist_binds_native_log_to_launcher_pid_and_size_limit(self) -> None:
        self.prepare()
        detector = controller.artifact_dirs(self.artifacts)["host_detector"]
        native = detector / "asan.999"
        native.write_text("native runtime output", encoding="utf-8")
        launch = {"status": "launched", "host_pid": 1001, "client_pid": 1002}
        with self.assertRaisesRegex(controller.M6Error, "PID does not match"):
            controller._allowlisted_artifacts(self.artifacts, launch)
        native.unlink()

        native = detector / "asan.1001"
        native.write_bytes(b"1234")
        with mock.patch.object(controller, "ASAN_LOG_MAX_BYTES", 3):
            with self.assertRaisesRegex(controller.M6Error, "ASan log exceeds"):
                controller._allowlisted_artifacts(self.artifacts, launch)

    def test_launch_manifest_and_exit_markers_are_strictly_bound(self) -> None:
        self.prepare()
        self.write_launch_evidence()
        paths = controller.artifact_paths(self.artifacts)
        launch = controller._parse_launch_manifest(
            paths["launch_manifest"], self.artifacts, self.game)
        self.assertEqual(launch["status"], "launched")
        self.assertEqual(launch["host_pid"], 1001)
        self.assertTrue(launch["process_exit_markers"]["host"]["clean_exit"])

        original_manifest = paths["launch_manifest"].read_text(encoding="utf-8")
        paths["launch_manifest"].write_text(
            original_manifest.replace("host_asan_runtime_loaded=1",
                                      "host_asan_runtime_loaded=0"),
            encoding="utf-8")
        with self.assertRaisesRegex(controller.M6Error, "host ASan runtime load"):
            controller._parse_launch_manifest(
                paths["launch_manifest"], self.artifacts, self.game)
        paths["launch_manifest"].write_text(original_manifest, encoding="utf-8")

        marker = paths["client_asan_exit_marker"]
        original_marker = marker.read_text(encoding="utf-8")
        marker.write_text(original_marker.replace("exit_code=0", "exit_code=86"),
                          encoding="utf-8")
        with self.assertRaisesRegex(controller.M6Error, "status does not match"):
            controller._parse_launch_manifest(
                paths["launch_manifest"], self.artifacts, self.game)

    def test_failed_launch_manifest_can_be_finalized_as_diagnostics(self) -> None:
        self.prepare()
        controller.command_deploy(self.root_args())
        path = controller.artifact_paths(self.artifacts)["launch_manifest"]
        path.write_text(
            "schema_version=2\n"
            "status=failed\n"
            "mode=emulator_proxy_dual_direct\n"
            "utc_unix_ms=123456789\n"
            "host_pid=0\n"
            "client_pid=0\n"
            "error=window contract was not established\n",
            encoding="utf-8")
        controller.command_restore(self.root_args())
        result = controller.command_finalize(self.root_args())
        self.assertTrue(result["ok"])
        manifest = json.loads(
            controller.artifact_paths(self.artifacts)["final_manifest"].read_text(
                encoding="utf-8"))
        self.assertEqual(manifest["launch_provenance"]["status"], "failed")
        self.assertEqual(manifest["launch_provenance"]["host_pid"], 0)
        self.assertIn("host/detector/process-exit.ini",
                      manifest["missing_expected_artifacts"])

    def test_failed_geometry_manifest_preserves_distinct_created_child_pids(self) -> None:
        self.prepare()
        controller.command_deploy(self.root_args())
        path = controller.artifact_paths(self.artifacts)["launch_manifest"]
        path.write_text(
            "schema_version=2\n"
            "status=failed\n"
            "mode=emulator_proxy_dual_direct\n"
            "utc_unix_ms=123456789\n"
            "host_pid=1001\n"
            "client_pid=1002\n"
            "error=final game window verification timed out\n",
            encoding="utf-8")
        controller.command_restore(self.root_args())
        result = controller.command_finalize(self.root_args())
        self.assertTrue(result["ok"])
        manifest = json.loads(
            controller.artifact_paths(self.artifacts)["final_manifest"].read_text(
                encoding="utf-8"))
        launch = manifest["launch_provenance"]
        self.assertEqual(launch["host_pid"], 1001)
        self.assertEqual(launch["client_pid"], 1002)
        self.assertIn("Diagnostic launcher-owned child process IDs", launch["pid_claim_scope"])

    def test_failed_manifest_rejects_partial_or_duplicate_child_pid_claims(self) -> None:
        self.prepare()
        path = controller.artifact_paths(self.artifacts)["launch_manifest"]
        template = (
            "schema_version=2\n"
            "status=failed\n"
            "mode=emulator_proxy_dual_direct\n"
            "utc_unix_ms=123456789\n"
            "host_pid={host}\n"
            "client_pid={client}\n"
            "error=window contract failed\n")
        for host_pid, client_pid in ((1001, 0), (0, 1002), (1001, 1001)):
            with self.subTest(host_pid=host_pid, client_pid=client_pid):
                path.write_text(
                    template.format(host=host_pid, client=client_pid), encoding="utf-8")
                with self.assertRaisesRegex(
                        controller.M6Error, "both zero or distinct nonzero"):
                    controller._parse_launch_manifest(
                        path, self.artifacts, self.game)

    def test_successful_launch_manifest_field_set_remains_exact(self) -> None:
        self.prepare()
        self.write_launch_evidence()
        path = controller.artifact_paths(self.artifacts)["launch_manifest"]
        path.write_text(
            path.read_text(encoding="utf-8") + "geometry_retry_count=1\n",
            encoding="utf-8")
        with self.assertRaisesRegex(controller.M6Error, "unexpected field set"):
            controller._parse_launch_manifest(path, self.artifacts, self.game)

    def test_finalize_hashes_only_allowlisted_files_records_pids_and_never_passes_dod(self) -> None:
        self.prepare()
        controller.command_deploy(self.root_args())
        paths = controller.artifact_paths(self.artifacts)
        directories = controller.artifact_dirs(self.artifacts)
        self.write_launch_evidence()
        for key in ("host_proxy_log", "client_proxy_log"):
            paths[key].write_text('{"trace":"present"}\n', encoding="utf-8")
        for key in ("host_unity_log", "client_unity_log"):
            paths[key].write_text("Unity log present\n", encoding="utf-8")
        for role in ("host", "client"):
            run = directories[f"{role}_run"]
            (run / "runtime.json").write_text('{"pid":1}\n', encoding="utf-8")
            (run / "trace.jsonl").write_text('{"event":"present"}\n', encoding="utf-8")
            (directories[f"{role}_profile"] / "private-profile.key").write_bytes(b"secret")
        screenshot_bytes = valid_png()
        (directories["ui"] / "host-0001-main-menu.png").write_bytes(screenshot_bytes)

        controller.command_restore(self.root_args())
        finalized = controller.command_finalize(self.root_args())
        self.assertTrue(finalized["ok"])
        self.assertEqual(finalized["definition_of_done"], "unproven")
        manifest_path = paths["final_manifest"]
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        self.assertEqual(manifest["launch_provenance"]["host_pid"], 1001)
        self.assertEqual(manifest["launch_provenance"]["client_pid"], 1002)
        self.assertIn("do not prove", manifest["launch_provenance"]["pid_claim_scope"])
        self.assertEqual(manifest["definition_of_done"]["overall_status"], "unproven")
        self.assertTrue(all(
            item["status"] == "unproven"
            for item in manifest["definition_of_done"]["criteria"]))
        artifact_names = {item["relative_path"] for item in manifest["artifacts"]}
        self.assertIn("host/run/trace.jsonl", artifact_names)
        self.assertIn("client/logs/proxy.jsonl", artifact_names)
        self.assertIn("host/detector/asan.1001", artifact_names)
        self.assertIn("client/detector/process-exit.ini", artifact_names)
        self.assertIn("ui/host-0001-main-menu.png", artifact_names)
        screenshot = next(
            item for item in manifest["artifacts"]
            if item["relative_path"] == "ui/host-0001-main-menu.png")
        self.assertEqual(screenshot["sha256"], digest(screenshot_bytes))
        self.assertEqual(screenshot["semantic_state_claim"], "none")
        self.assertFalse(any("private-profile" in name for name in artifact_names))
        self.assertNotIn("secret", manifest_path.read_text(encoding="utf-8"))
        self.assertEqual(manifest["missing_expected_artifacts"], [])
        self.assertEqual(
            manifest["asan_detector_contract"]["runtime"]["sha256"],
            digest(self.contents["asan_runtime"]))
        self.assertTrue(manifest["launch_provenance"]
                        ["process_exit_markers"]["host"]["clean_exit"])

        state_before_repeat = (self.artifacts / controller.STATE_NAME).read_bytes()
        repeated = controller.command_finalize(self.root_args())
        self.assertTrue(repeated["already_finalized"])
        self.assertEqual(state_before_repeat, (self.artifacts / controller.STATE_NAME).read_bytes())
        audited = controller.command_audit(self.root_args())
        self.assertTrue(audited["ok"])
        self.assertEqual(audited["definition_of_done"], "unproven")

        screenshot_path = directories["ui"] / "host-0001-main-menu.png"
        tampered_screenshot = bytearray(screenshot_bytes)
        tampered_screenshot[screenshot_bytes.index(b"IDAT") + 4] ^= 0x01
        screenshot_path.write_bytes(tampered_screenshot)
        failed_screenshot_audit = controller.command_audit(self.root_args())
        self.assertFalse(failed_screenshot_audit["ok"])
        self.assertTrue(any("PNG IDAT CRC mismatch" in error
                            for error in failed_screenshot_audit["errors"]))
        screenshot_path.write_bytes(screenshot_bytes)

        (directories["host_run"] / "trace.jsonl").write_text(
            '{"event":"changed"}\n', encoding="utf-8")
        failed_audit = controller.command_audit(self.root_args())
        self.assertFalse(failed_audit["ok"])
        self.assertTrue(any("changed after finalize" in error
                            for error in failed_audit["errors"]))

        manifest_path.write_text(
            manifest_path.read_text(encoding="utf-8") + " ", encoding="utf-8")
        status = controller.command_status(self.root_args(expect="finalized"))
        self.assertFalse(status["ok"])
        self.assertFalse(status["final_manifest_valid"])

    def test_release_profile_is_explicit_omits_asan_and_deploys_only_release_inputs(
            self) -> None:
        result = self.prepare_release()
        self.assertTrue(result["ok"])
        state = self.state()
        self.assertEqual(
            state["prepare_options"]["execution_profile"],
            controller.RELEASE_EXECUTION_PROFILE)
        self.assertEqual(set(state["sources"]), {"launcher", "proxy", "emulator"})
        self.assertEqual(state["expected_sha256"], {
            "genuine": digest(self.contents["genuine"]),
            "emulator": digest(self.contents["release_emulator"]),
            "proxy": digest(self.contents["proxy"]),
            "launcher": digest(self.contents["launcher"]),
        })

        paths = controller.artifact_paths(self.artifacts)
        ini = controller.parse_ini(paths["launcher_ini"], "Release INI")
        self.assertEqual(ini["mode"], controller.RELEASE_LAUNCHER_MODE)
        self.assertEqual(
            pathlib.Path(ini["host_process_exit_marker"]),
            paths["host_process_exit_marker"])
        self.assertEqual(
            pathlib.Path(ini["client_process_exit_marker"]),
            paths["client_process_exit_marker"])
        self.assertFalse(any("asan" in key.casefold() for key in ini))
        plan = json.loads(paths["capture_plan"].read_text(encoding="utf-8"))
        self.assertEqual(plan["execution_profile"], controller.RELEASE_EXECUTION_PROFILE)
        contract = plan["launcher_contract"]
        self.assertNotIn("asan_detector", contract)
        self.assertEqual(contract["detector_contract"], "none")
        self.assertEqual(
            contract["memory_safety_contract"],
            controller.RELEASE_MEMORY_SAFETY_CONTRACT)
        self.assertFalse(contract["asan_runtime_required"])
        self.assertFalse(contract["asan_options_injected"])

        game = controller.game_paths(self.game)
        self.assertFalse(game["asan_runtime"].exists())
        deployed = controller.command_deploy(self.root_args())
        self.assertEqual(deployed["condition"], "deployed")
        self.assertEqual(
            game["renamed_emulator"].read_bytes(), self.contents["release_emulator"])
        self.assertEqual(game["active_sdk"].read_bytes(), self.contents["proxy"])
        self.assertFalse(game["asan_runtime"].exists())
        restored = controller.command_restore(self.root_args())
        self.assertEqual(restored["condition"], "restored")
        self.assertEqual(game["active_sdk"].read_bytes(), self.contents["genuine"])
        self.assertFalse(game["renamed_emulator"].exists())
        self.assertFalse(game["asan_runtime"].exists())

    def test_release_profile_forbids_asan_source_and_preserves_runtime_baseline(
            self) -> None:
        with self.assertRaisesRegex(controller.M6Error, "forbids --asan-runtime"):
            self.prepare_release(asan_runtime=str(self.asan_runtime))

        baseline = b"preexisting-non-deployed-runtime\0"
        game_runtime = controller.game_paths(self.game)["asan_runtime"]
        game_runtime.write_bytes(baseline)
        self.prepare_release()
        paths = controller.artifact_paths(self.artifacts)
        self.assertFalse(paths["recovery_asan_runtime"].exists())
        self.assertEqual(self.state()["bindings"]["recovery_asan_runtime"], None)
        controller.command_deploy(self.root_args())
        self.assertEqual(game_runtime.read_bytes(), baseline)
        controller.command_restore(self.root_args())
        self.assertEqual(game_runtime.read_bytes(), baseline)

    def test_release_restore_fails_closed_if_runtime_baseline_changes(self) -> None:
        self.prepare_release()
        controller.command_deploy(self.root_args())
        game = controller.game_paths(self.game)
        game["asan_runtime"].write_bytes(b"unexpected-runtime")
        with self.assertRaisesRegex(controller.M6Error, "pre-existing baseline"):
            controller.command_restore(self.root_args())
        self.assertEqual(game["active_sdk"].read_bytes(), self.contents["proxy"])
        self.assertEqual(
            game["renamed_emulator"].read_bytes(), self.contents["release_emulator"])

    def test_default_asan_profile_still_requires_runtime(self) -> None:
        with self.assertRaisesRegex(controller.M6Error, "requires --asan-runtime"):
            self.prepare(asan_runtime=None)
        parsed = controller.build_parser().parse_args([
            "prepare", "--artifact-root", str(self.artifacts),
            "--game-dir", str(self.game), "--launcher", str(self.launcher),
            "--proxy", str(self.proxy), "--emulator", str(self.emulator),
            "--asan-runtime", str(self.asan_runtime), "--run-label", "parser-test",
        ])
        self.assertEqual(parsed.execution_profile, controller.ASAN_EXECUTION_PROFILE)

    def test_release_schema_v3_launch_and_markers_finalize_without_asan_contract(
            self) -> None:
        self.prepare_release()
        controller.command_deploy(self.root_args())
        self.write_release_launch_evidence()
        launch = controller._parse_launch_manifest(
            controller.artifact_paths(self.artifacts)["launch_manifest"],
            self.artifacts, self.game, controller.RELEASE_EXECUTION_PROFILE)
        assert launch is not None
        self.assertEqual(launch["status"], "launched")
        self.assertTrue(launch["process_exit_markers"]["host"]["clean_exit"])
        self.assertIn("resource-sampling", launch["pid_claim_scope"])

        controller.command_restore(self.root_args())
        finalized = controller.command_finalize(self.root_args())
        self.assertTrue(finalized["ok"])
        manifest = json.loads(
            controller.artifact_paths(self.artifacts)["final_manifest"].read_text(
                encoding="utf-8"))
        self.assertEqual(
            manifest["execution_profile"], controller.RELEASE_EXECUTION_PROFILE)
        self.assertEqual(manifest["detector_contract"], "none")
        self.assertNotIn("asan_detector_contract", manifest)
        self.assertEqual(
            manifest["memory_safety_contract"]["memory_safety_contract"],
            controller.RELEASE_MEMORY_SAFETY_CONTRACT)
        self.assertFalse(
            manifest["memory_safety_contract"]["live_game_emulator_instrumented"])
        self.assertTrue(controller.command_audit(self.root_args())["ok"])

    def test_release_schema_v3_rejects_positive_asan_attestation(self) -> None:
        self.prepare_release()
        self.write_release_launch_evidence()
        path = controller.artifact_paths(self.artifacts)["launch_manifest"]
        path.write_text(
            path.read_text(encoding="utf-8").replace(
                "host_asan_dynamic_runtime_loaded=0",
                "host_asan_dynamic_runtime_loaded=1"),
            encoding="utf-8")
        with self.assertRaisesRegex(controller.M6Error, "ASan-negative"):
            controller._parse_launch_manifest(
                path, self.artifacts, self.game,
                controller.RELEASE_EXECUTION_PROFILE)


if __name__ == "__main__":
    unittest.main()
