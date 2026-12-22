# Risk of Rain 2 instance launcher

This Windows-only helper exists for authorized local compatibility runs where two game processes
must inherit different process-local EOS environments. It is intentionally launched through the
desktop automation surface rather than a terminal.

The launcher reads `ror2_launch.ini` beside its executable. In `proxy_single` or `proxy_dual` mode
it creates a fresh 256-bit proxy identity key in memory and never writes or prints that key. In
`emulator_dual` mode it applies separate `EOSR_DATA_DIR`, `EOSR_CONFIG`, `EOSR_RUN_DIR`, instance,
and display-name settings to the two children. Steam must be completely exited before launch so the
host game inherits the private environment from the newly started Steam client.

`emulator_proxy_dual_direct` combines both environment sets for an evidence run. The two game
processes share one proxy run ID and one in-memory proxy identity key, while each receives a distinct
proxy instance label and proxy log plus distinct emulator data, configuration, and run paths. The
launcher requires fresh manifest, Unity-log, and proxy-log paths, enables lifecycle-level emulator
tracing alongside the proxy's complete API/Tick stream, starts both game executables directly, and
appends the exact launcher-owned argument sequence
`-screen-fullscreen 0 -screen-width 1280 -screen-height 720 --enableCrossplay -monitor 2`.
Hybrid `game_args` may contain other game options but cannot supply a fullscreen, screen-width,
screen-height, crossplay, or monitor switch; complete override tokens are rejected
case-insensitively. Configured arguments are parsed and Windows-safely re-serialized before this
owned tail is appended, so malformed quoting cannot consume or reinterpret the owned switches.

The ASan hybrid mode expects the game-facing `EOSSDK-Win64-Shipping.dll` to be the verified trace
proxy and its fixed, colocated `EOSSDKOriginal.dll` to be the verified ASan-instrumented EOS
Reimagined image. Its configuration also names the fixed colocated
`clang_rt.asan_dynamic-x86_64.dll`. The launcher does not install, rename, back up, or restore any
DLL. Use a separate fail-closed staging helper, pin the official/proxy/emulator/runtime hashes, and
restore the official SDK and any pre-existing runtime state after both game processes have exited.

Its configuration must include `mode=emulator_proxy_dual_direct`, absolute `game_exe`, `game_dir`,
`launch_manifest`, host/client Unity and proxy log paths, and the following paired fields:

```ini
run_id=m6-private-01
host_instance=host
client_instance=client
host_data_dir=C:\absolute\capture\host\data
host_config=C:\absolute\capture\host\data\eosr.json
host_run_dir=C:\absolute\capture\host\run
host_display=Host
client_data_dir=C:\absolute\capture\client\data
client_config=C:\absolute\capture\client\data\eosr.json
client_run_dir=C:\absolute\capture\client\run
client_display=Client
asan_runtime_path=C:\absolute\game\Risk of Rain 2_Data\Plugins\x86_64\clang_rt.asan_dynamic-x86_64.dll
host_asan_log_prefix=C:\absolute\capture\host\detector\asan
client_asan_log_prefix=C:\absolute\capture\client\detector\asan
host_asan_exit_marker=C:\absolute\capture\host\detector\process-exit.ini
client_asan_exit_marker=C:\absolute\capture\client\detector\process-exit.ini
```

The corresponding configuration files and directories must already exist, and every manifest/log
output must be absent before launch. Host/client data, configuration, run, detector-prefix, and
exit-marker paths must be distinct. The ASan prefix check rejects any existing `asan` or
`asan.*` entry. The launcher generates the shared 256-bit proxy key only after these checks and
never writes or prints it.

## Uninstrumented Release fallback

`emulator_proxy_dual_direct_release` is the explicit live-game fallback for an uninstrumented
Release emulator. It preserves the ASan hybrid mode's dual direct-executable launch, proxy and
emulator environments, launcher-owned arguments, monitor placement, captions, exact geometry,
PID/image ownership checks, and retained process handles. It does not provide live in-process
memory-safety instrumentation. Schema-3 artifacts therefore declare
`execution_profile=release_uninstrumented_v1`, `detector_contract=none`, and
`memory_safety_contract=external_process_resource_sampling_v1`; an evidence validator must require
the separate instrumented harness/canary evidence and per-cycle live-process resource samples.

Use the same required hybrid fields for `game_exe`, `game_dir`, `launch_manifest`, Unity logs,
proxy logs, run ID, role instances, and emulator directories/configuration/display names. Select the
Release mode and replace all ASan settings with exactly these generic marker settings:

```ini
mode=emulator_proxy_dual_direct_release
host_process_exit_marker=C:\absolute\capture\host\process-exit.ini
client_process_exit_marker=C:\absolute\capture\client\process-exit.ini
```

The Release mode rejects `asan_runtime_path`, `host_asan_log_prefix`,
`client_asan_log_prefix`, `host_asan_exit_marker`, and `client_asan_exit_marker` even when a value
is empty. It removes any inherited `ASAN_OPTIONS` from both child environments, never configures a
native ASan log, and fails before a successful manifest if either live game process has loaded a
`clang_rt.asan*` dynamic runtime. The manifest and both generic exit-marker paths must be fresh,
absolute, pairwise distinct from the Unity/proxy outputs, and have existing parent directories.

The corresponding `*_direct` modes start `Risk of Rain 2.exe` itself. They fail unless Windows has
exactly one enabled non-primary monitor, establish Per-Monitor-V2 DPI awareness before inspecting
any window, retain each launched process handle, and verify that every discovered HWND still belongs
to the live requested image. Dual direct launches place the host and client windows on opposite
sides of the secondary work area; overlap is permitted. Placement never activates either role.
The launcher labels their captions `Risk of Rain 2 [HOST]` and `Risk of Rain 2 [CLIENT]` and reapplies
the captions and placement during the bounded startup-settling interval. ASan can leave Unity's
window temporarily unresponsive while it performs an uncached assembly scan, so final readiness
uses one shared five-minute deadline and polls both roles every second. Every poll re-discovers and
reapplies both placements when needed; an already-exact window is verified without sending a
redundant synchronous caption update to a temporarily hung Unity UI thread. Success requires both
current HWNDs to prove the exact contract in that same poll. Before writing a successful manifest it synchronously verifies the live expected PID and
image, exact caption, exact 1280x720 client pixels, both client-area corners inside that monitor's
work area, and the selected `HMONITOR`. A timeout remains a launch failure and reports each role's
real PID, last observed mismatch, elapsed time, and shared poll count. The separate PID-targeted game control tool is responsible for focusing the
intended role immediately before a visible screenshot.

This tool does not modify the game installation, bypass launcher checks, automate authentication,
or interact with public matchmaking.

In ASan hybrid mode, before the launcher writes `status=launched`, it proves both PIDs are still the
exact requested game image and that each process has loaded exactly one ASan dynamic runtime, from
the configured fixed path. The schema-2 manifest binds those PIDs to the runtime, process images, per-role native log
prefixes, exact fatal `ASAN_OPTIONS`, and per-role exit-marker paths. Any validation failure before
that manifest terminates the launcher-owned, uncommitted child processes.

After writing the manifest, the launcher retains both process handles until both real process exits
have been observed. It then requires exactly one direct regular native log named `asan.<pid>` under
each fresh role prefix, bounded to 64 MiB, containing exactly one `AddressSanitizer Init done` marker
and none of `ERROR: AddressSanitizer`, `SUMMARY: AddressSanitizer`, `LeakSanitizer`,
`DEADLYSIGNAL`, `Sanitizer CHECK failed`, or `ABORTING`. (The known Windows
`AddressSanitizer: failed to intercept` diagnostic is not classified as a finding.) Only then does
it write the schema-2 per-role
`process-exit.ini`. A successful marker binds the role, PID, exit code, runtime path, exact
`ASAN_OPTIONS`, log path and size, clean detector counts, and retained-handle observation. Missing,
empty, arbitrary, duplicated, oversized, reparse-point, wrongly named, or finding-bearing logs
cannot produce successful exit markers; nonzero game exits are explicitly marked and make the
launcher fail.

In Release fallback mode, the successful schema-3 launch manifest binds the exact mode/profile,
both PIDs and normalized process images, `host_process_exit_marker` and
`client_process_exit_marker`, `process_exit_monitor=launcher_retained_process_handles`,
`asan_runtime_required=0`, `asan_options_injected=0`, and per-role
`*_asan_dynamic_runtime_loaded=0`. A failed Release manifest still identifies schema 3, the Release
mode/profile, detector and memory-safety contracts, zero-valued ASan flags, available real PIDs,
and a sanitized error; a prelaunch failure may have PID 0 and omit paths/images that were not yet
validated.

After a successful Release manifest, the launcher keeps both native process handles until it has
observed both exits. Each schema-3 generic marker records `status=zero_exit` or
`status=nonzero_exit`, role, PID, normalized process image, exit code and timestamp, plus
`process_exit_observed=1`, `process_handle_retained_until_exit=1`,
`process_image_verified_at_launch=1`, `asan_dynamic_runtime_loaded=0`, and
`asan_options_injected=0`. Both markers also repeat the Release execution, detector, and external
memory-sampling contracts. A nonzero child exit creates a `nonzero_exit` marker and makes the
launcher fail; missing or inconsistent schema-3 launcher evidence must fail validation.

These launcher artifacts do not prove that a Lobby appeared in the browser, that callbacks arrived
on a later Tick, that a roster reached two members, or that resource use stayed bounded. Those
claims still require the paired proxy/emulator traces, semantic UI checkpoints, and bounded process
resource samples. The evidence validator must independently re-read and bind all launcher artifacts;
their mere presence is insufficient.

MSVC Release links use `/Brepro` because the M6 controller pins this executable by SHA-256; clean
builds from the same source and toolchain are therefore byte-for-byte stable.
