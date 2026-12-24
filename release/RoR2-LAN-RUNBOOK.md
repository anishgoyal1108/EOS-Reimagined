# Risk of Rain 2 — two-machine Windows ↔ Linux/Proton LAN alpha runbook

This is the Phase 2 acceptance procedure for a real cross-platform LAN mesh. The single-machine
half (our DLL loads in RoR2 under Proton, EOS initializes, login + lobby drive cleanly, discovery
binds) is already proven on the Linux/Flatpak-Steam host; see the run evidence below. This runbook
covers the part that genuinely needs a **second machine on the same subnet**.

## Preconditions

- Both machines own Risk of Rain 2 (appid **632360**) and are on the **same LAN / subnet**
  (broadcast reachable), or have each other's IPv4 in `peer_seeds`.
- Same EOS Reimagined build on both (same `emulator_build` string in `runtime.json`). **Build both
  artifacts from the same committed revision** — the build id embeds `git describe --dirty`, so two
  builds from dirty/divergent trees produce different `emulator_build` strings (and different DLL
  bytes). Commit first, then build both machines' artifacts from that revision.
- Firewall allows **UDP 55789–55798** (discovery + P2P) and **inbound LAN TCP** to the game
  process (the authenticated mesh uses an ephemeral TCP port). See `wiki/users/getting-started.qmd`.
- Both instances use the **same `discovery_ports`** (default `[55789, 55798]`) — a different range
  forks the mesh.

## Machine A — Linux + Flatpak Steam + Proton (already staged)

RoR2's `EOSSDK-Win64-Shipping.dll` is already replaced with our build and an `alphatester`
instance is provisioned (`trace_level: full`, `log_level: trace`, discovery `55789–55798`). To
(re)install and launch headlessly:

```sh
# from the repo root; artifact path MUST be absolute
ART="$(pwd)/build-win/EOSSDK-Win64-Shipping.dll"
./build-mgr/eosr-manager-cli install-and-launch 632360 "$ART"
```

Mute audio for the run (optional): start `mute_new_streams.sh` (mutes only the game's new stream)
before launch. Restore Epic's original when done (game closed):

```sh
REC="$HOME/.local/share/eos-reimagined-manager/games/6a5fa70658f0688fd6278b20ecf1eedb/targets/<target-id>.json"
./build-mgr/eosr-manager-cli restore "$REC"
```

## Machine B — Windows (or a second Linux/Proton box)

1. Build/copy the matching artifact:
   - Windows game: `EOSSDK-Win64-Shipping.dll` (native MSVC or the MinGW cross-build).
   - Native Linux game: `libEOSSDK-Linux-Shipping.so`.
2. Install with the packaged **GUI manager** (novice path) or the same `install-and-launch` CLI.
   Confirm the target is the Unity `…_Data/Plugins/x86_64/` DLL and health reads **Original** before
   install (so Epic's original is backed up and restorable).
3. Give Machine B its own display name and the **same discovery ports** as Machine A.
4. If broadcast does not cross the link (VPN/routed), set `peer_seeds` on both to include the other
   machine's IPv4 (`EOSR_PEER_SEEDS="<A-ip>,<B-ip>"` or the `peer_seeds` config array).

## Run the trial

::: {.callout-important}
**Same Steam account on both machines?** Steam refuses to run the same game twice on one account at
once ("You are logged in on another computer already playing…"). Do **not** click *Continue* (it
disconnects the other machine). Instead put **one** machine into **Steam → Go Offline** and launch
there — EOS Reimagined needs no Steam online session, so offline mode lets both copies run
simultaneously. (A second Steam account that owns the game works too.) Also note: a GUI game cannot be
launched over SSH/WinRM — it needs the machine's **interactive desktop session** to render.
:::

1. Launch RoR2 on **both** machines. Wait for each to reach the main menu (our DLL writes
   `runtime.json` and begins discovery; ~2 min cold boot under Proton).
2. On Machine A, host a **private lobby / Quickplay** from RoR2's multiplayer menu.
3. On Machine B, open the lobby browser / join flow and join A's lobby.
4. Play far enough to exchange P2P traffic (start the run, move around).

## What to capture and verify

On each machine, the instance's newest run under `…/instances/<slug>/data/traces/run-*/`:

- `runtime.json` — same `emulator_build`, `os`/`wine` line, `discovery_ports`.
- Run summary (`eosr-manager-cli runs <trace-root>`): after the two peers meet you should see, on at
  least one side, **`discover_count > 0`, `handshake_count > 0`, `adopt_count > 0`**, and after a
  match **`p2p_bytes_sent/received > 0`**. (On the single Machine-A run these are 0 — no peer yet.)
- In the trace: a `net`/handshake lifecycle, the peer adopted under a key-derived id, `EOS_Lobby_*`
  join succeeding on the joiner, and `EOS_P2P_*` open/close with byte counts.

## Turn failures into regressions

For every behavioral mismatch the trial exposes (a call that returns the wrong code, a hang, a
join that never completes), add a **red-before-green** unit test under `tests/unit/` reproducing it
against the real header contract, then fix. Historical RoR2 findings already fixed and re-confirmed
on Machine A: the `EOS_Connect_CopyProductUserExternalAccountByIndex` avatar-lookup no longer
returns `NotFound` every frame (once only), and held `LobbyDetails` handles follow `UpdateLobby`
instead of going stale.

## Finish

Close RoR2 on both machines, then **restore** the original Epic DLL on each and verify the restored
file's SHA-256 matches the pre-install original (Machine A original:
`2da698f28c0f73adbf420321d8aa3d7db20a64bfcc74fe2947284e4a012206a8`). A restore refuses if Steam
changed the live file (Externally changed) — use Steam's *Verify integrity of game files* then retry.

## Single-machine evidence already captured (2026-07-27, Machine A)

- RoR2 (632360) under Flatpak Steam + `proton-cachyos-11.0-20260602`; our DLL loaded, `wine 11.0`.
- `EOS_Initialize` → Success; discovery bound on **55789**; `sdk_initialized: true`.
- RoR2 drove **Connect/Auth login + Lobby create/update/poll** entirely against our implementation:
  **15,371 `EOS_Success`**, **6 `EOS_NotFound`** (all correct — absent optional attributes / mapping),
  0 crashes, 0 `NotImplemented`.
- Sanitized support bundle produced from the real ~78 MiB run: no `profile.key`, no absolute user
  path, instance label aliased to `instance#0`.
- Authenticated two-process C-ABI mesh probe (`integration_abi_mesh`) passes on the real artifact.
