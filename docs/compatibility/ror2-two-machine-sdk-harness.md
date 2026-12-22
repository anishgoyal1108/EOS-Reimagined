# Two-machine Lobby SDK harness

Status: **execution pending**. The file protocol and validator pass all 19 automated simulated-file
tests, but this repository does not claim a successful run on two physical Windows PCs. This
harness exercises the public EOS SDK surface through `lobby_node.exe`; it never launches Risk of
Rain 2 and does not replace the required trace from a legitimate, launcher-verified game install.

## Purpose

`tests/e2e/two_machine_lobby.py` extends the existing two-process Lobby oracle across two Windows
machines. The PCs use normal LAN discovery for emulator traffic and a shared SMB/UNC session
directory only for explicit coordination and evidence. The coordinator:

- exchanges the two key-derived ProductUserIds through `host.peer-id` and `client.peer-id`;
- validates create, owner-only publication, discovery, and the `build_id` search attribute;
- requires the same owner-first, exact-two roster on both machines;
- validates the public `player_count=1` member attribute and private-attribute filtering;
- releases leave only after both joined snapshots and attributes agree;
- validates member-left, then releases and validates destroy;
- requires the fixed client join prefix `JOINED notification -> join callback -> lobby update`, then
  accepts only the two emulator callback-manager variants explicitly enumerated by the harness for
  the update callback/member-update pair;
- requires clean completion, distinct session-scoped Windows-installation proofs, matching
  pre-launch node/DLL provenance, unchanged post-run binaries, and complete hash-checked evidence
  from both roles.

## Prerequisites

- Two Windows PCs on the same IPv4 broadcast domain.
- A writable SMB share accessible at the same UNC path from both PCs.
- The same EOS-Reimagined revision and exact `two_machine_lobby.py` file on both PCs, including
  matching local builds of `lobby_node.exe` and `EOSSDK-Win64-Shipping.dll`. Do not point the
  harness at a game directory.
- Separate local profile directories for host and client. Keep them between runs when checking
  stable identity, and never place them on the share.
- Windows Firewall rules allowing the two local binaries to use LAN UDP discovery on the selected
  range (default `45940-45949`) and the advertised TCP mesh connection.

Use a fresh shared session and fresh local work directory for every attempt. The harness refuses to
overwrite a role claim, stream, result, or prior local session workspace.

## Run one lifecycle

From a checkout on the coordinator, prepare a unique session:

```powershell
python .\tests\e2e\two_machine_lobby.py prepare `
  --share-root \\LAB-SHARE\eosr-lobby
```

The command prints the new `session_dir`. Substitute that exact UNC path for `SESSION` below. Start
the coordinator in one terminal; it can run on either test PC:

```powershell
python .\tests\e2e\two_machine_lobby.py coordinate `
  --session-dir "SESSION" `
  --startup-timeout 300
```

On the host PC, start the host role with paths local to that PC:

```powershell
python .\tests\e2e\two_machine_lobby.py run-node `
  --session-dir "SESSION" `
  --role host `
  --machine-id PC-HOST `
  --node C:\eosr\build\windows-release\Release\lobby_node.exe `
  --dll C:\eosr\build\windows-release\Release\EOSSDK-Win64-Shipping.dll `
  --local-work-root C:\eosr-two-pc\work `
  --profile-dir C:\eosr-two-pc\profiles\host
```

On the client PC, start the client role with that PC's local paths:

```powershell
python .\tests\e2e\two_machine_lobby.py run-node `
  --session-dir "SESSION" `
  --role client `
  --machine-id PC-CLIENT `
  --node C:\eosr\build\windows-release\Release\lobby_node.exe `
  --dll C:\eosr\build\windows-release\Release\EOSSDK-Win64-Shipping.dll `
  --local-work-root C:\eosr-two-pc\work `
  --profile-dir C:\eosr-two-pc\profiles\client
```

`PC-HOST` and `PC-CLIENT` must be distinct stable display labels. Omitting `--machine-id` uses the
local FQDN. The labels are for operator readability only and cannot establish that two physical PCs
participated. Each `run-node` command independently reads the local Windows `MachineGuid` and emits
only a session-scoped HMAC-SHA-256 proof. The coordinator rejects matching proofs even when the
labels differ. Both commands remain attached while their local process runs and tee stdout/stderr to
the terminal, local workspace, and shared live streams.

## Evidence and interpretation

The prepared schema-v2 `session.json` starts with `execution.status = "pending"`. It also pins a
fresh 256-bit proof salt and the SHA-256 of the exact harness script. The salt limits correlation
between sessions; the raw `MachineGuid` is never written to the share, terminal, manifests, or
result. A session contains:

- `claims/`: exclusive role and coordinator ownership records, including the installation proof,
  harness hash, and pre-launch node/DLL basename, size, and SHA-256;
- `control/`: peer identities and the atomically published leave/destroy/abort gates;
- `streams/`: live per-role JSONL and stderr used by the coordinator;
- `state/`: running/final process and evidence status from each PC, bound back to its claim;
- `evidence/<role>/`: copied config, `runtime.json`, `trace.jsonl`, stdout, stderr, and a SHA-256
  manifest that re-hashes both local binaries after process exit;
- `result.json`: written once by the coordinator as `passed` or `failed`.

A `passed` result is valid only for that prepared SDK-harness session. It means two different
Windows-installation proofs, the exact pinned harness build, identical and unchanged role binaries,
the full Lobby lifecycle oracle, clean process exits, and all evidence integrity checks succeeded.
The proof is intentionally not hardware attestation: cloned or deliberately modified Windows
`MachineGuid` values can defeat the physical-host inference. It is also not evidence that Risk of
Rain 2 itself invoked the same APIs or observed the same callback order.

To validate the coordination logic without launching a node or opening the network:

```powershell
python -m py_compile .\tests\e2e\two_machine_lobby.py `
  .\tests\e2e\test_two_machine_lobby_harness.py
python .\tests\e2e\test_two_machine_lobby_harness.py -v
```
