# RoR2 M6 semantic evidence

`tools/ror2_m6_evidence.py` is the offline semantic layer for a stopped or finalized
same-PC capture. It never drives the game, modifies the installation, or treats a screenshot as
proof. It streams these fixed inputs:

- `host/logs/proxy.jsonl` and `client/logs/proxy.jsonl`;
- each role's chronological lifecycle stream, including allowlisted `trace.64.jsonl` through
  `trace.1.jsonl` rotations followed by the live `trace.jsonl`;
- `capture-plan.json`, `m6-controller-state.json`, both `run/runtime.json` files, and
  `launch/launch-manifest.ini`, to bind the exact fixed controller hash contract, paired run,
  role labels, Windows runtime, lifecycle trace mode, launch mode, and PIDs;
- the two Unity logs, only for explicit crash markers;
- `audit/final-manifest.json`, when present, only to bind input hashes.

Run it without `--require-pass` to get a diagnostic report even when evidence is missing:

```powershell
python tools/ror2_m6_evidence.py `
  --artifact-root C:\path\to\m6-same-pc-08 `
  --pretty `
  --output C:\tmp\m6-same-pc-08-semantic-report.json
```

Add `--require-pass` for a CI-style exit code: zero means all thirteen criteria passed, one means
at least one is `unproven` or `failed`, and two means the command itself could not run. A missing
operation is `unproven`; a malformed stream, synchronous callback, mismatched roster, non-success
completion, or other explicit contradiction is `failed`.

When controller state is `finalized`, the final manifest is mandatory: its file hash must match
the finalized controller-state anchor, its fixed pins/root/plan hash must match, it may report no
missing expected artifacts, and it must bind the exact proxy, lifecycle, runtime, launch-manifest,
and Unity-log bytes analyzed. For a non-finalized stopped capture, an absent final manifest remains
`unproven` rather than being silently treated as provenance.

Lifecycle rotations are consumed oldest-to-newest. Sequence numbers must be unique and include
zero, but physical line order may contain warning-only inversions (with diagnostics capped): the
trace sink writes the rotation marker numbered `N+1` before the event numbered `N` that triggered
rotation. Normal closure requires the proxy's call-only `EOS_Initialize` observation, plus bound
successful `EOS_Platform_Release` and `EOS_Shutdown` call/return pairs in that order.
The pinned proxy routes `EOS_Initialize` through its x64 argument-opaque tail-jump trampoline, so
no return record can be emitted without replacing that ABI path. The validator therefore requires
exactly one self-correlated Initialize call and explicitly rejects an Initialize return. It does
not invent an Initialize result: later successful lobby operations and the exact successful
Shutdown return provide the independently observed configured-runtime and closure evidence.

The per-cycle analyzer requires the full trace chain rather than a callback name alone. In
particular, Find must lead to a positive result count, copied search result, and details handle for
the host Lobby token before Join begins. Public attributes used for criterion 5 must be copied
after that details record and before Join. The client details must match the host's PUID, capacity,
settings, and run-keyed public-attribute digests. This proves only attributes explicitly copied by
the game; it does not infer unqueried attributes. Both roles must explicitly enumerate the same two
PUID tokens.
Notifications must have a valid nonzero registration and enclosing Tick. A generic LobbyUpdate
can signal membership state; MemberStatus must name the client and carry JOINED/LEFT for the
phase, while MemberUpdate alone is never membership proof. Every observed Lobby asynchronous
operation--including UpdateLobby and operations outside the selected window--must bind exactly one
call/return/completion and have `call.order < return.order < tick_order < callback.order`, with the
Tick return also present. The terminal host criterion accepts either a successful
`EOS_Lobby_DestroyLobby`, or the narrower sole-owner `EOS_Lobby_LeaveLobby` path. Leave qualifies
only after the proxy has shown the authoritative one-member host roster and the emulator lifecycle
stream contains exactly one redacted `lobby_terminal` record with reason `sole_owner_leave`, bound
to the same lifecycle correlation and ordered strictly
`Leave call < terminal record < Leave return < successful callback`. The validator also requires
the complete host Leave call counts in the proxy and lifecycle streams to match before joining them
by ordinal. A missing, duplicate, malformed, unmatched, or misordered terminal signal never
promotes Leave. Captures made before this signal existed, including M6-08, remain unproven and are
not retroactively reinterpreted.

## Resource evidence schema

Resource evidence is optional and must be supplied explicitly with `--resource-evidence`. Keep it
outside the controller artifact allowlist, for example `C:\tmp\m6-same-pc-08-resources.json`.
Its exact top-level shape is:

```json
{
  "artifact_kind": "ror2_m6_resource_evidence",
  "schema_version": 1,
  "run_id": "m6-same-pc-08",
  "bounds": {
    "max_private_bytes_growth": 268435456,
    "max_working_set_bytes_growth": 268435456,
    "max_handle_count_growth": 512
  },
  "roles": {
    "host": {
      "pid": 37292,
      "process_identity": {
        "creation_time_100ns": 133969998000000000,
        "image_path": "c:\\games\\risk of rain 2\\risk of rain 2.exe"
      },
      "samples": [
        {
          "cycle": 0,
          "phase": "baseline",
          "time_utc": "2026-07-18T21:30:00Z",
          "private_bytes": 123,
          "working_set_bytes": 123,
          "handle_count": 123
        }
      ],
      "termination": {"observed": true, "exit_code": 0, "forced": false}
    },
    "client": {
      "pid": 37956,
      "process_identity": {
        "creation_time_100ns": 133969998010000000,
        "image_path": "c:\\games\\risk of rain 2\\risk of rain 2.exe"
      },
      "samples": [],
      "termination": {"observed": false, "exit_code": null, "forced": null}
    }
  },
  "deadlock_watchdog": {
    "status": "passed",
    "scope": "ten_cycle_sequence",
    "timeout_seconds": 120,
    "observed_exit_codes": {"host": 0, "client": 0}
  },
  "use_after_free_detector": {
    "status": "unproven",
    "detector": null,
    "scope": "both_ror2_processes_full_capture",
    "evidence_file": null,
    "evidence_sha256": null,
    "detector_exit_code": null
  }
}
```

The validator requires exactly one sample for cycle 0 with phase `baseline` and one after each
cycle 1 through 10 with phase `after-cycle-N`, for both roles. The sampler records each host/client
pair with the same UTC ISO-8601 timestamp. Timestamps must increase strictly; baseline must precede
the first selected cycle, and every cycle sample must follow that cycle's terminal callback while
preceding the next cycle. Each peak-minus-baseline value must remain within its explicit
operator-selected bound. Bounds are empirical limits for this ten-cycle run, not a mathematical
proof about all future runs.

Deadlock progress has one deliberately narrow trace alternative: when a fully proven ten-cycle
window is selected, both role streams must reach their cycle-terminal callback inside a later
Tick, and those Tick orders must advance strictly across all ten cycles. This passes only the
`selected_ten_cycle_interval_only` subclaim. It does not assert deadlock freedom before, after, or
outside that observed interval. An explicit failed resource watchdog still makes the subclaim
fail.

`use_after_free_detector` is deliberately separate. The external resource document remains schema
version 1; its detector object and arbitrary evidence file can never establish a pass. An explicit
legacy detector failure still fails closed, while a claimed legacy pass remains `unproven`.

A UAF pass is available only from a finalized controller-schema-v2 capture using
`asan_dynamic_native_log_v1`. The validator binds these fixed binaries: the instrumented emulator
`CDD48003CC6B29DB5F351646AF6CC2C6C4071C48F98F20E97DD9EDD8A4762489`, dynamic ASan runtime
`D7CB4DA3BAC32D7D3AF185BE4703F90F7B46C329F35BA095A47B872BF0B92220`, and launcher
`B180ACD853364DB580488E64F293B7B76CBB75033191CB6DA43EAA8CF84482AB` (229,376 bytes).
The capture plan, integrity-protected controller state, staged launcher bytes, launch manifest,
exit markers, native logs, and finalized artifact hashes must all agree.

The pinned launcher gives final dual-window readiness one shared 300,000 ms deadline, polling at
1,000 ms. Every poll re-discovers both current top-level windows and success requires both exact
1280x720, secondary-monitor, role-caption contracts in that same poll. An already exact window
uses a read-only fast path; no caption or placement message is sent. A child-process exit or image
identity mismatch fails immediately instead of consuming the geometry retry window.

A successful schema-v2 launch manifest retains its exact native-detector field set. A failed
schema-v2 diagnostic manifest has only the fixed common fields plus `error`; its host/client PIDs
must be either both zero (no child identities established in the manifest) or two distinct nonzero
Windows PIDs preserved after a post-creation geometry failure. Those PIDs are diagnostic only and
cannot establish window readiness, detector initialization, UI state, or Lobby behavior. Historical
finalized artifacts remain immutable; the immediately preceding schema-v2 launcher revision stays
recognizable as historical evidence but cannot acquire a pass under this newer geometry contract.

The capture plan must name detector contract `asan_dynamic_native_log_v1`, launch-manifest schema
2, process-exit-marker schema 2, exactly one required initialization marker, and zero required
finding markers. The finalized manifest must repeat those values together with the required loaded,
exit-observed, retained-handle, and process-exit-monitor attestations; extra, omitted, or changed
contract fields fail closed.

For each role, the launch manifest must report the exact trace PID, exact game image and runtime
paths, `*_asan_runtime_loaded=1`, role-specific log prefix, exit-marker path, and exact process-local
`ASAN_OPTIONS`, with `process_exit_monitor=launcher_retained_process_handles`. The only accepted
detector directory contents are:

```text
host/detector/process-exit.ini
host/detector/asan.<host-pid>
client/detector/process-exit.ini
client/detector/asan.<client-pid>
```

Each schema-v2 exit marker must be `clean_exit`, carry its exact role and PID, record exit code zero,
attest both exit observation and retained handle, and exactly bind the runtime, prefix, absolute log
path, `asan.<pid>` filename, byte size, marker counts, and options. Each native log must be a direct
regular non-reparse file, nonempty, no larger than 64 MiB, and contain exactly one
`AddressSanitizer Init done`. Any occurrence of `ERROR: AddressSanitizer`,
`SUMMARY: AddressSanitizer`, `LeakSanitizer`, `DEADLYSIGNAL`, `Sanitizer CHECK failed`, or
`ABORTING` fails the claim. Known Windows interceptor warnings are not findings by themselves.

Even clean native files are insufficient without both role PIDs completing the selected ten-cycle
window and normally closing their proxy and emulator streams. Criterion 13 passes only when this
native chain, normal sampled-process exits, bounded resource samples, deadlock evidence, stable
Unity logs, and all other safety subclaims pass together. Missing, empty, extra, arbitrary,
mismatched, nonzero-exit, or finding-bearing detector evidence fails closed. Older captures remain
unproven rather than being reinterpreted as native detector runs.

## Read-only atomic sampler

The companion sampler opens only the two exact PIDs for process-query/read access. Initialize the
file with consciously selected empirical bounds, then sample at baseline and after each completed
cycle:

```powershell
python tools/ror2_m6_resource_sample.py init `
  --output C:\tmp\m6-same-pc-08-resources.json `
  --run-id m6-same-pc-08 --host-pid 37292 --client-pid 37956 `
  --max-private-bytes-growth 268435456 `
  --max-working-set-bytes-growth 268435456 `
  --max-handle-count-growth 512

python tools/ror2_m6_resource_sample.py sample `
  --output C:\tmp\m6-same-pc-08-resources.json `
  --cycle 0 --phase baseline

# Repeat after each completed cycle, changing both values through cycle 10.
python tools/ror2_m6_resource_sample.py sample `
  --output C:\tmp\m6-same-pc-08-resources.json `
  --cycle 1 --phase after-cycle-1
```

If the sampler is started before normal UI exits, it can retain query/synchronize handles and
observe both exit codes. `--normal-exit-observed` is an explicit operator attestation and is never
inferred from exit code zero. Without that attestation, even two zero exits leave the sampler's
watchdog subclaim `unproven`:

```powershell
python tools/ror2_m6_resource_sample.py wait-exit `
  --output C:\tmp\m6-same-pc-08-resources.json `
  --timeout-seconds 120 --normal-exit-observed
```

Every update is written as a complete temporary JSON document, flushed, and atomically replaced.
Duplicate cycle samples are rejected. The sampler always initializes UAF coverage as `unproven`
and never changes it. The sampler rejects JSON deeper than 128 levels and JSON documents larger
than 8 MiB; the validator also limits individual JSONL records to 4 MiB and non-streaming JSON
control documents to 64 MiB.

At initialization the sampler binds each role to the supplied PID, Windows process creation time,
and normalized full executable image path. Every sample reads identity and metrics from the same
retained process handle and rejects a mismatch before changing the evidence document. `wait-exit`
likewise verifies identity on each synchronize handle and retains those handles through exit-code
observation, so numeric-PID reuse cannot silently attach a later process to the capture.
