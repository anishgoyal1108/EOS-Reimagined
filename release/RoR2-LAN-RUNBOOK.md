# Risk of Rain 2 on two machines: Windows and Linux with Proton

How to play one match between two machines on the same network, and how to check from the trace files that
they met. The short version for players is in `wiki/users/games.qmd`.

## Before you start

- Both machines have Risk of Rain 2 (Steam app **632360**) in the same version and are on the **same subnet**,
  or have each other's IPv4 address in `peer_seeds`.
- Both use the same EOS Reimagined build: the same `emulator_build` string in `runtime.json`. If you build it
  yourself, **build both files from the same committed revision**. The build id embeds `git describe --dirty`,
  so two builds of different trees have different strings and different bytes.
- The firewall allows **UDP 55789-55798** (discovery and P2P) and **inbound TCP from the local network** to the
  game. The TCP port changes with each start unless `mesh_port` is set. See `wiki/users/getting-started.qmd`.
- Both use the **same `discovery_ports`** (default `[55789, 55798]`). With different ranges they do not meet.
- Each has its own `display_name`.

## Linux with Steam and Proton

The game loads the Windows file. Install it with the manager's window, or on the command line:

```sh
# from the root of the repository; the path of the file must be absolute
SDK="$(pwd)/build-win/EOSSDK-Win64-Shipping.dll"
./build-mgr/eosr-manager-cli install-and-launch 632360 "$SDK"
```

## Windows, or a second Linux machine with Proton

1. Take the matching file: `EOSSDK-Win64-Shipping.dll`, built with Visual Studio or MinGW.
2. Install it with the manager's window or with the same `install-and-launch` command. The target is the
   file in `Risk of Rain 2_Data/Plugins/x86_64/`, and its health must read **Original** before you install, so that
   Epic's file is backed up and can be restored.
3. If a broadcast does not reach the other machine (VPN or routed network), set `peer_seeds` on both
   (`EOSR_PEER_SEEDS="<first-ip>,<second-ip>"` or the `peer_seeds` list in `eosr.json`).

## Play

**One Steam account on both machines?** Steam does not run a game twice on one account. Do not press
*Continue* in its question, because that disconnects the other machine. Put **one** machine into
**Steam, Go Offline** and start the game there; EOS Reimagined needs no connection to Steam. Two accounts that
both own the game work too. Start the game on the machine's own desktop, not over SSH or WinRM.

1. Start the game on **both** machines with cross-play on, and wait for the main menu. The first start under
   Proton can take two minutes.
2. On one machine, open a lobby from the multiplayer menu.
3. On the other, join it with the companion while the game is running. The game's own invitations need Epic's
   overlay, which does not exist here:

   ```sh
   eosr-companion rooms 55830
   eosr-companion join 55830 ID
   ```

4. Start the run and move around.

## What the trace shows

Each machine has a folder for each run under `.../instances/<slug>/data/traces/run-*/`:

- `runtime.json` has the same `emulator_build` and `discovery_ports` on both.
- `eosr-manager-cli runs <trace-root>` shows, after the two have met, **`discover_count > 0`** and
  **`handshake_count > 0`** and **`adopt_count > 0`** on at least one side, and after a match
  **`p2p_bytes_sent`** and **`p2p_bytes_received`** above 0. Without another player they are 0.
- The trace has the handshake, the other player under an id made from its key, the successful
  `EOS_Lobby_JoinLobby` of the player who joined, and the `EOS_P2P_*` calls with their byte counts.

If a call answers differently from what the game expects, or a join never completes, write a **unit test
that fails** under `tests/unit/` against the SDK's header first, and then the fix.

## Finish

Close the game on both machines and **restore** Epic's file on each:

```sh
REC="$HOME/.local/share/eos-reimagined-manager/games/<game-id>/targets/<target-id>.json"
./build-mgr/eosr-manager-cli restore "$REC"
```

The restored file must have the SHA-256 it had before you installed. A restore refuses if Steam changed the
file in the meantime; then use Steam's *Verify integrity of game files*.
