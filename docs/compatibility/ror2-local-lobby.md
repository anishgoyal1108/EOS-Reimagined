# Risk of Rain 2 local Lobby milestone

## Status

The SDK-level milestone is implemented and passes the Windows two-process harness. Two independent
processes dynamically load the built `EOSSDK-Win64-Shipping.dll`, acquire stable and distinct
key-derived Product User IDs, create and discover a Lobby, copy its details, join, agree on the
two-member roster, receive deferred callbacks and notifications, leave, destroy, and shut down. One
CTest invocation runs ten fresh process pairs. A separate long-lived target keeps both processes and
their EOS initialization, platform, login, and notification registrations alive for 40 consecutive
Lobby cycles.

Partial M1 runtime evidence is now captured from a launcher-verified, legitimately owned Steam install at
build `21587608`, with the owner's explicit authorization. Two independent single-process sessions
used an exact-parity forwarding proxy around the genuine Epic-signed EOS SDK. The first recorded the
create/update/details/public-settings/game-start/leave path; the second recorded the same core path
plus `EOS_LobbySearch_Find`. In that second session EOS returned `Success`, reported six raw results,
and copied all six result handles, while the in-game browser displayed no Lobbies. The defensible
conclusion is that this is consistent with game-side post-search processing, filtering, or rendering;
it is neither evidence that EOS returned zero results nor evidence that any returned Lobby was
visible or joinable.

These two captures are deliberately **not** represented as a paired host/client trace. They have
different run and HMAC identity namespaces, contain no observed `JoinLobby`, and establish no
cross-process roster. The machine-readable [compatibility artifact](ror2-eos-api.json) aggregates
their per-session observations as a set union while preserving separate provenance, ordering, and
identity scopes. M6, the ten-cycle two-game same-PC run, remains pending. M5, the physical two-PC LAN
run, is explicitly skipped until a second PC is available.

All game-runtime evidence currently applies only to Steam build `21587608`. No Epic Games Store
binary or Steam-to-Epic pairing has been exercised. The SDK harness is storefront-neutral, but that
does not establish game-build parity. M6 means two independent RoR2 processes and windows on one PC;
it is not native split screen and does not test shared input/controller routing.

The work is based on upstream `main` commit
[`46e4b4f`](https://github.com/anishgoyal1108/EOS-Reimagined/commit/46e4b4fcc4ea9aab8f91e3a27333fffb5f904f97).
The live GitHub ref was checked on 2026-07-17 and had no newer commit.

## Evidence boundary for the game installations

The earlier directory under `D:\game` contained FitGirl/RUNE repack markers, a substituted Steam API
DLL, and no matching Steam manifest. Its read-only observations remain historical static evidence
only and are disqualified from runtime claims.

The authorized runtime source is the separate official Steam installation verified by
`D:\SteamLibrary\steamapps\appmanifest_632360.acf`. Its manifest reports app `632360`, installed state,
build `21587608`, successful update state, and the expected depot manifest. Before deployment the
installed tree contained 2,395 files totaling 3,208,983,811 bytes. The game executable is Unity
`2021.3.33f1`, 653,824 bytes, with SHA-256
`931B6D8F111DCEBBE102733B3FF85023335E404356E7A88C5816962D556B7878`.

The genuine native EOS DLL in that official installation is:

- SDK string: `1.16.1-27379709`
- SHA-256: `2DA698F28C0F73ADBF420321D8AA3D7DB20A64BFCC74FE2947284E4A012206A8`
- Authenticode: valid Epic Games Inc. signature
- PE machine: Windows x64
- export table: 672 named exports, ordinals 1 through 672

The diagnostic proxy was deployed only for the two authorized captures and was then removed. The
official location was restored byte-for-byte to the genuine DLL above; no `EOSSDKOriginal.dll`
remains in the game directory. Recovery copies and trace evidence are retained below the repository's
`artifacts/authorized-ror2/steam-21587608` directory. This does not rehabilitate or use the older
repack tree.

## RoR2's statically compiled EOS shape

The earlier metadata-only scan of `RoR2.dll` and its managed `EOS.dll` wrapper came from the
disqualified `D:\game` tree. It found 589 EOS call sites across 13 families, but the official Steam
tree has different managed-module hashes, so that high-level call graph is retained only as
historical guidance and is not asserted to describe build `21587608`. Runtime observations below
take precedence wherever they conflict.

A fresh census of the official Steam tree scanned 161 managed and native modules; four touched EOS.
There were no native PE static or delay imports. Exact ECMA-335 `ImplMap` decoding found 615 EOS
P/Invoke rows in the managed wrapper and 613 unique entry points; the duplicate aliases are
`EOS_Auth_Login` and `EOS_Platform_Create`. `RoR2.dll` has no EOS P/Invoke row; its raw `EOS_Ecom`
string is therefore not misreported as one. The scan retains 614 unique raw EOS-looking strings as
candidates, but classifies none as dynamic imports without independent resolver-linkage evidence. The
Release emulator has 638 named exports and satisfies all 613 unique managed requirements: zero
loader-fatal, P/Invoke-required, or proved dynamic-required symbols are missing. The signed reference
SDK has 672 named exports. The portable
[`ror2-eos-import-census.json`](ror2-eos-import-census.json) preserves every metadata row, token,
forwarded member, import scope, relative module path, and module hash. These are static metadata and
PE-table results only; no module was loaded and no runtime workflow was observed.
All 161 suffix-selected module candidates parsed successfully. An invalid PE/ELF, malformed metadata
table, invalid `ImplMap` target, or other unparseable candidate now marks the census incomplete and
makes the inspection command fail instead of silently reporting zero requirements.

The Lobby path relevant to the first milestone separates genuine runtime facts from historical
static guidance:

- `EOS_Lobby_CreateLobby` uses API version 9. Every observed build-21587608 call supplied the local
  user, capacity four, `PermissionLevel = JoinViaPresence`, presence enabled, and invites enabled.
  RoR2 later uses `EOS_LobbyModification_SetPermissionLevel` with `PublicAdvertised` when the player
  selects Public; run 01 observed that transition. The earlier static scan reported a null/zero
  explicit Lobby ID, RTC, join-by-ID, and `bDisableHostMigration` plus the `gbx_internal` bucket, but
  the M1 proxy did not decode those fields. They remain historical compatibility guidance to be
  recorroborated on the official build.
- The genuine search session used `MaxResults = 50`, equality filters on `_mh` and `build_id`, and
  called Find/result-count/result-copy. The earlier clipboard-ID `MaxResults = 1` path is historical
  static guidance only.
- The genuine sessions registered Lobby-update, join-accepted, invite-received, and invite-accepted
  notifications. They did not register member-update or member-status notifications in the captured
  workflows.
- `player_count` was observed as a redacted public attribute key. `EOS_Lobby_JoinLobby` v4,
  details-handle admission rather than JoinById, and the `RoR2EOS` P2P socket name still come only
  from the earlier high-level scan; M6 must establish the actual join ABI and path.

The full function, attribute-key, hash, and limitation inventory is in
[`ror2-eos-api.json`](ror2-eos-api.json). It now contains authorized runtime result codes, API
versions, per-capture call/return/callback deferral summaries, and redacted attribute key/type
observations for each independent M1 capture. It deliberately has no global cross-capture event
sequence. Static import evidence and runtime invocation evidence remain separate facts.

## Configuration and identity

EOS Reimagined reads `eosr.json` from its per-user data directory. `EOSR_DATA_DIR` chooses that
directory; `EOSR_CONFIG` may select another JSON file. Useful per-instance fields include
`instance_label` (alias `instance_name`), `display_name`, `discovery_ports`, `enable_lan`,
`discovery_mode`, `trace_level`, and `trace_dir`.

Identity is not a caller-selected string. Each data directory owns a persistent X25519 profile key.
The 32-lowercase-hex Product User ID is derived from its public key plus Product, Sandbox, and
Deployment IDs, so peers can recompute it from the key proved by the handshake. Give simultaneous
instances separate data directories:

```powershell
$env:EOSR_DATA_DIR = 'C:\eosr-ror2\host'
$env:EOSR_CONFIG = 'C:\eosr-ror2\host\eosr.json'
```

Use different directories for the client and the same discovery range for both. These are self-issued
emulator identities; they prove possession of a profile key, not an Epic account or game license.

For the Phase 6 same-PC layout, put this in the host directory's `eosr.json`; in the client copy,
change `instance_name` to `"client"` and `display_name` to `"Client"`:

```json
{
  "instance_name": "host",
  "display_name": "Host",
  "discovery_ports": [55789, 55798],
  "enable_lan": true,
  "discovery_mode": "broadcast_and_loopback",
  "trace_level": "full",
  "trace_dir": "logs"
}
```

`broadcast_and_loopback` is the sole supported discovery mode; loopback is forced into the automatic
target list even when adapter enumeration fails. The brief's caller-selected `product_user_id` is
explicitly rejected because it cannot pass the authenticated key proof. Its `log_path` filename is
also rejected rather than misread as a directory; use `trace_level` plus `trace_dir` (or a
launcher-owned `EOSR_RUN_DIR`). Rejected compatibility fields produce structured config diagnostics.

At platform startup the EOS log emits a reproducibility banner containing the exact source/build ID,
configuration, compiler, PID, Product ID, Product User ID, discovery port, and TCP mesh port.
`runtime.json` also records the build ID, configuration, compiler, OS, instance label, and resolved
non-secret configuration. Trace records carry the PID, a privacy-safe local PUID fingerprint, and
separate `net/listen` and `net/mesh_listen` records for the actual UDP and TCP ports.

## Implemented Lobby contract

The portable platform owns and ticks a real Lobby implementation. The create/search/details/join/
update/leave/destroy path is functional through the public C ABI; unsupported RTC, invite, and
overlay operations return a safe result or deferred `EOS_NotImplemented` completion according to
their ABI shape.

Important state and lifetime guarantees are:

- copied options, strings, attributes, and handle state never retain caller memory;
- modification, search, details, platform, and interface handles use opaque monotonic generations,
  so stale tokens cannot become valid again through address reuse;
- externally supplied Epic Account and Product User ID handles are checked against the process-lifetime
  ID registry before any `valid` or string-field read across Lobby, Friends, UserInfo, Presence, P2P,
  and Sessions; fabricated non-null handles follow each API's ordinary invalid-input shape;
- release retires a generation before waiting for in-flight leases; callback and notification
  registries use the same retirement/quiescence model;
- asynchronous completions are never fired by the initiating EOS call and become eligible only on a
  later `EOS_Platform_Tick`;
- Lobby and Sessions searches build their next query, result set, and peer wait set off-handle and
  commit them only after retaining the completion. A successful `Find` first snapshots an immutable
  active query; later setters configure only the next `Find`, so they cannot change the in-flight
  validation, result cap, retry set, or completion. Rejected Finds preserve the prior readable
  results, and releasing an in-flight search suppresses its delegate while cleanup completes;
- the creator is owner and member zero, capacity cannot be exceeded, only the authority admits or
  removes members, and accepted state mutations advance a monotonic Lobby revision;
- only the owner can destroy a Lobby or use the seven Lobby-wide modification operations (bucket,
  permission, capacity, invites, allowed platforms, add attribute, and remove attribute); a joined
  non-owner's destroy completes later with `EOS_Lobby_NotOwner` without leaving, mutating state, or
  sending network traffic, and `UpdateLobby` independently rejects a forged non-owner Lobby-wide
  snapshot;
- RoR2's captured API-v9 permission transition is regression-tested: initial `JoinViaPresence` is
  absent from ordinary search until an owner modification makes it `PublicAdvertised`. The fixture
  also preserves the earlier static bucket/default-field expectations without relabeling those as
  runtime observations; presence-enabled state is preserved through wire snapshots and `CopyInfo`;
- search details reveal public Lobby attributes, owner, capacity, and available slots, but not the
  member roster or member attributes before an authorized join;
- private Lobby and local-member attributes live only in the originating process's overlay and are
  stripped from search summaries and every network snapshot; public/private visibility changes are
  applied atomically without disclosing private values to the host or another member;
- modification handles retain explicit deltas, not a replacement snapshot: `UpdateLobby` rechecks
  current ownership and applies those deltas to the newest Lobby/member state, so a stale handle
  cannot clobber unrelated changes made after the handle was created;
- a successful join installs the authority's full snapshot in a game-invisible admitting state,
  completes a request-bound admission ACK exchange, and only then exposes the Lobby or makes the join
  callback eligible. The host holds the exact seat provisionally for 12 seconds; the client retries
  the ACK for 6 seconds and reports success after either the host's echo or a valid signed handoff
  proves the seat was committed. That proof is sticky across later owner cycles. If the ACK window
  expires, the client retries an idempotent cleanup Leave for a bounded 5 seconds. A disconnected
  authority is not marked contacted; on reconnect, an already-retained or newly received handoff can
  still recover Success before any cleanup Leave enters the current authority's transport. Once one
  does, Success remains blocked while that identity owns the Lobby. Removal/absence completes cleanup
  as `EOS_TimedOut`; a signed transition away makes the old Leave non-executable and may restore
  Success. Exact Leave success, a
  current-authority roster omitting the member, or an authenticated terminal proves removal. Silence
  or predecessor disconnect does not: after the cleanup window the callback reports `EOS_TimedOut`
  and the exact membership moves to a bounded, game-invisible, same-ID-blocking quarantine. Fair
  round-robin low-rate cleanup retries continue without another game callback or notification until
  authenticated absence, terminal, or exact Leave evidence converges the record. A handoff normally
  retargets cleanup; self-promotion closes the hidden seat internally. Lease expiry removes only the
  matching unacknowledged member revision.
  A permanently lost predecessor handoff plus permanent predecessor loss cannot be resolved from a
  successor identity alone; that exact record intentionally remains fail-closed in quarantine until
  transferable authority proof is added to the protocol.

The broader `JoinLobbyById` implementation, although not referenced by RoR2's managed code, uses a
non-mutating probe of every authenticated peer. It waits for replies or the bounded window, chooses
the lexicographically smallest eligible authority, and sends the mutating commit only to that peer.
Because invite and presence proofs are not implemented, probes and searches expose only
public-advertised Lobbies, and new unauthorized details-handle admissions plus every by-ID attempt
fail closed for restricted permission levels even when the caller knows the Lobby ID. A join the
player accepted outside the game is the exception: it finds and enters a join-via-presence Lobby. An
already-seated details-handle member remains idempotently successful.

Explicit `DestroyLobby` always closes the Lobby and never migrates it. Graceful owner leave or
promotion may publish an owner-signed handoff; graceful Leave requires migration to be enabled,
while explicit `PromoteMember` does not. Both return `EOS_AlreadyPending` while a provisional
admission exists. An abrupt owner disconnect cannot produce that proof and closes the cached Lobby
fail-closed instead of electing a new authority locally.

## Authenticated LAN protocol

Portable peers use wire protocol version 5. Discovery advertisements are untrusted hints. A TCP peer
is adopted only after `Noise_XX_25519_ChaChaPoly_SHA256` proves its persistent static key in a
Product/Sandbox/Deployment-bound transcript. Subsequent TCP frames are ChaCha20-Poly1305 sealed with
strict directional counters. The router recomputes and stamps the authenticated source ID, rejects
wrong-product or wrong-destination frames, and synthesizes peer lifecycle events internally.

A terminal peer is quarantined from every outbound path and receives one bounded final input
snapshot. Already-authenticated stream or datagram messages hold source-scoped dispatch leases;
`peer_disconnected` is emitted exactly once only after those messages finish. Buffered frames beyond
one tick's 1,024-frame budget drain on later ticks, same-ID readoption remains blocked through the
disconnect listener chain, and stop/restart epochs prevent old-generation work from crossing into a
new router run.

Search summaries are count-only and public-attribute-only. Full snapshots are delivered only to
members and are revision-monotonic. Every Lobby payload decoder requires exact end-of-input; trailing
bytes, oversized collections, invalid identities, stale snapshots, and transport-injected lifecycle
messages are rejected. Equal-revision authoritative snapshots must be exact wire matches. An
ordinary details-handle `JoinLobby` response at the details revision must also match every
authenticated public summary field, including owner; a direct owner-changing response must come from
the expected current authority and advance the revision.

Join, leave, and member-update retries are idempotent on `(authenticated source, request ID, exact
request bytes)`. Each exact-byte response-cache family retains at most 32 entries per authenticated
peer. One bounded connection-scoped 256-ID request-ID replay window is shared across all three
operations, so cache eviction cannot make an old Join, Leave, or member update executable again as
the same or a different mutation. The window accepts modest cross-Lobby and cross-operation
reordering but prevents a reserved ID or an ID below its floor from mutating again. Invalid
nonexistent and wrong-incarnation
requests do not reserve an ID; once a known peer targets a hosted matching incarnation, reservation
precedes state-dependent verdicts. Reusing a cached ID with different bytes also fails closed, and
disconnect purges both cache and replay state. Member updates name the Lobby
and member revisions they observed; the authority accepts only the current member revision and only
one unresolved update per membership, assigns the new authoritative revision, and returns the full
accepted snapshot before the client completion can fire. Delayed U1-after-U2 updates and old leaves
from before a rejoin cannot regress or remove current state. Each hosting tenure records its starting
revision; a Leave prepared below that boundary is rejected with the current snapshot, so an
A-to-B-to-A owner cycle cannot execute A's old cleanup against the later seat even if the member
revision matches. A signed current-owner snapshot that proves the local member absent converges a lost
leave response; disconnect also removes the peer's pending membership.

Admission success is itself transactional: the host binds a provisional seat to the source, request,
incarnation, and exact member revision; the client installs the snapshot in a hidden admitting state
and sends an idempotent ACK; and the callback remains pending until the host echoes that ACK or a
signed authority handoff proves the seat committed. The proof stays sticky. If every echo is lost,
the pending callback transitions after six seconds to a retrying exact cleanup Leave. No disconnected
target is marked contacted; on reconnect, an already-retained or newly received handoff can recover
Success before a Leave is accepted for transport. After a Leave enters the current authority's
transport, Success remains blocked while that identity owns; removal/absence completes cleanup as
`EOS_TimedOut`, while a signed transition away makes the old Leave non-executable and may restore
Success. Authenticated removal proof resolves cleanup immediately; otherwise a
further bounded five-second window ends with `EOS_TimedOut` and the exact record enters
game-invisible, same-ID-blocking quarantine. Quarantine retries at low rate with persistent
round-robin fairness until a signed current-authority absence, terminal, or exact Leave success
converges it; a handoff normally retargets cleanup, while self-promotion closes the hidden seat
internally. No second game callback or hidden-state notification is emitted. A predecessor
disconnect is not portable removal proof. A lost ACK also converges fail-closed through lease expiry
and a corrective roster broadcast. A valid matching current-revision member update is implicit proof
that the admitted snapshot was installed and retires the provisional seat.

An authenticated snapshot or terminal from a possible future authority can arrive before the
predecessor handoff that would authorize it. The client retains, but does not apply, at most 16
distinct snapshot revisions per source per Lobby plus that source's newest terminal. It drains them
only after the signed owner chain selects the source. Conflicting same-revision snapshots or a
seventeenth candidate record a high-water mark and fail closed; only a valid direct record from the
selected current authority strictly newer than the complete retained/overflow high-water mark can
repair and resume the stream.

Authoritative Lobby snapshot and terminal fan-out uses a bounded publication outbox when the local
router rejects a send for output capacity. Records are keyed by peer, Lobby ID, and incarnation;
newer revisions coalesce older snapshots, and a terminal replaces an equal-revision snapshot. The
record owns its payload after local Lobby erasure, retries fairly at 250 ms with at most 64 attempts
per frame, and is purged when that authenticated peer generation disconnects. Per-peer and aggregate
byte caps plus a record cap prevent backpressure from creating unbounded retained state. Accepted TCP
frames remain reliable, while rejected submissions converge through this explicit retry layer.

The deterministic fault suite drives the real outbound `message_router::send` serialization and size
gate through complete top-level envelopes, then substitutes a deterministic scheduler at the Lobby
handler boundary. Peer lookup, Noise sealing, OS queues/sockets, and inbound router dispatch remain
covered separately by live-router tests. The scheduler delays, drops, duplicates, and explicitly
reorders individual destination tickets. A persistent bidirectional link disconnect drops in-flight
tickets, emits the router's Connect-then-Lobby lifecycle to both endpoints, and rejects later traffic.

The required fault matrix now uses genuine serialized exchanges: duplicate accepted joins remain one
member; a dropped join response retries with byte-identical request/cached response; destroying a host
while its search result is delayed makes the stale join fail; joined client and migration-disabled host
disconnects remove/close state and block later sends; two clients whose probes see the final slot receive
one success and one `EOS_Lobby_TooManyPlayers`; two public `UpdateLobby` broadcasts delivered N+1 then N
retain the newer revision and value; and an unknown attribute type inside a full Lobby envelope is
rejected atomically before a valid packet at that advertised revision succeeds.

## Resource and work bounds

The network path is explicitly bounded:

| Resource | Bound |
|---|---:|
| Accepted frame body / established-peer output | 4 MiB |
| One handshake's retained output | 64 KiB |
| Aggregate peer/handshake/self output | 16 MiB |
| Authenticated live peers / handshakes / dials | 64 / 32 / 64 |
| Frames decoded per stream per tick | 1,024 |
| Bytes read per stream per tick | 256 KiB |
| UDP datagrams / accepted sockets per tick | 256 / 64 |
| Lobby members / Lobby attributes / member attributes | 64 / 64 / 64 |
| Search parameters / results | 64 / 200 |
| One string value of a Lobby or member attribute or a search parameter | 8,192 bytes |
| String values of one Lobby / one member together | 128 KiB / 32 KiB |
| Lobby rows of one search answer; rows past it are left out | 2 MiB |
| Join / membership-response cache, per family | 256 global, 32 per authenticated peer |
| Shared Join/Leave/member-update replay window | 256 IDs per authenticated connection |
| Deferred future-authority records | 16 snapshot revisions plus one newest terminal per source per Lobby |
| Authoritative publication outbox | 4,096 records; 4 MiB per peer; 16 MiB aggregate |
| Publication retry work / interval | 64 records per frame / 250 ms |
| P2P socket connections | 32 per remote, 2,048 aggregate |
| P2P incoming / delayed packet retention | 4 MiB and 4,096 packets each |
| P2P pending connection / overflow records | 4,096 / 4,096 |
| P2P notification fan-out attempts | 4,096 per frame |
| Retained one-shot callbacks / live registrations / queued notification events | 4,096 / 4,096 / 4,096 per platform |
| Transaction retry interval / ordinary deadline | 250 ms / 5 s |
| Join ACK-to-cleanup transition / cleanup callback window / host provisional-seat lease | 6 s / 5 s / 12 s |
| Hidden quarantine cleanup retry / per-frame retry work | 5 s / 16 records |
| Pending plus quarantined join operations | 4,096 |

Lobby IDs are capped at the EOS 60-byte override limit and Product User IDs at the vendored EOS
limit. Listener removal is quiescent and safe from inside a callback; per-tick work budgets prevent a
single peer or callback producer from monopolizing a frame.

## Automated evidence

The settled Windows matrix passes in Debug, Release, and MSVC AddressSanitizer configurations. The
final Release DLL is 1,100,288 bytes and has SHA-256
`3D78454DF56899B273639ED3D02C09C8A70AD0270A082C2C03403A9C073226D2`.

- 666/666 unit cases with 24,626 assertions in Debug, Release, and AddressSanitizer;
- all 12 CTest targets pass in all three configurations, including the exact import-census parser,
  dynamically loaded Lobby/runtime ABI checks, authenticated ABI mesh, ten-pair fresh-process E2E,
  40-cycle long-lived E2E, evidence persistence, and the simulated two-machine coordinator;
- direct integration suites pass 16/16 cases and 1,433 assertions in every configuration. The
  focused Lobby DLL case has 496 assertions, while the symbol census remains 79/79. Presence in that
  census is not a claim of complete behavioral coverage for every export;
- the dynamically loaded integration path resolves and invokes 64 functions: eight bootstrap and
  56 Lobby-family functions;
- the final AddressSanitizer build passes CTest, the 666-case unit suite, the 16-case integration
  suite, its trace test, 69 Python tests, fresh 10/10 E2E, long-lived 40/40 E2E, and both authenticated
  mesh workers with no sanitizer finding;
- focused publication-outbox regressions cover coalescing, terminal precedence, retry after local
  erasure, peer-generation purge, fairness, and every declared count/byte/work cap;
- callback-admission and backpressure rollback regressions span Lobby, Sessions, Presence, Auth,
  Connect, and P2P; rejected bounded-queue admissions leave no tentative state, pending work, or
  cached query committed;
- the schema-v2 two-machine coordinator's 19 tests bind MachineGuid proof, exact harness hash, and
  evidence provenance, and reject two labels from the same Windows installation identity.

The E2E oracle requires contiguous event sequence numbers, the exact nonempty Lobby ID on every
Lobby-bearing event, and success from every operation callback. Its complete host transcript is:

`create callback -> update callback -> JOINED status notification -> member-update notification -> LEFT status notification -> destroy callback`

The client transcript has a fixed prefix and suffix with exactly two explicitly enumerated emulator
callback-manager variants in the middle:

`JOINED status notification -> join callback -> lobby-update notification -> (member-update notification -> update callback | update callback -> member-update notification) -> lobby-update notification -> leave callback`

This is the emulator's tested oracle; it is not a claim about the genuine SDK or Risk of Rain 2's
runtime ordering. Version regressions accept every implemented historical option layout from
`1..LATEST`, including Create v9 and Join v4, while zero and future layouts fail in their documented
safe shape. Nested `EOS_Lobby_LocalRTCOptions` coverage pins outer availability at Create v6, Join
v3, JoinById v1, and JoinRTCRoom v1; null and historical valid nested layouts are accepted, and zero
or future nested layouts are rejected without over-reading older outer structures.

The fresh-process controller closes that oracle only after both child processes have exited and both
stdout/stderr readers have reached EOF. It drains every remaining status, requires exactly one
`ready` and one terminal `complete` per role with a stable Product User ID, then reruns the exact
callback/notification contract. A fake-node regression appends a duplicate callback after
`complete`; the terminal pass rejects it.

Successful E2E evidence is retained from an allowlist of config, runtime, trace, stdout, and stderr
files. Each captured artifact is recorded by relative path, byte size, and SHA-256; `latest.json`
points to the newest manifest, failed runs are retained, and transient workspace/profile/control
trees are removed. Cleanup failure fails the suite and retains a failed manifest. Finalized evidence
is bounded to 5 suites x 10 runs; active and unfinalized suite directories are never pruned by a
different controller. Suite manifests also pin path-free basename/size/SHA-256 provenance for the
DLL and `lobby_node`, hashes for the controller/oracle scripts, and the Python implementation and
version. The oracle rehashes retained artifacts and rejects size, parse, provenance, artifact-set,
artifact-error, or privacy-policy mismatches.

All three newest fresh-process suites passed 10/10 pairs:

| Configuration | Retained manifest | Host/client peak working set |
|---|---|---:|
| Debug | `build/windows-debug/lobby-e2e-runs/lobby-e2e-20260718-024416-c4a1a822/manifest.json` | 8,826,880 / 8,839,168 B |
| Release | `build/windows-release/lobby-e2e-runs/lobby-e2e-20260718-023224-764734db/manifest.json` | 6,238,208 / 6,250,496 B |
| AddressSanitizer | `build/windows-asan/lobby-e2e-runs/lobby-e2e-20260718-023249-e37f63bf/manifest.json` | 65,519,616 / 60,440,576 B |

The long-lived oracle waits for process EOF, drains and validates every event through EOF, and then
revalidates every cycle's exact callback/notification contract and post-destroy absence. All three
final runs completed 40/40 cycles with 40 unique nonempty Lobby IDs, stable per-role PIDs and Product
User IDs, no teardown-absence failure, no cap exceedance, no artifact error, and empty stderr:

| Configuration | Retained manifest | Host/client PIDs | Host/client peak working set | Host/client cycles 33-40 range |
|---|---|---:|---:|---:|
| Debug | `build/windows-debug/lobby-e2e-long-lived-runs/lobby-e2e-20260718-024428-b9613186/manifest.json` | 32884 / 31964 | 9,248,768 / 8,949,760 B | 49,152 / 61,440 B |
| Release | `build/windows-release/lobby-e2e-long-lived-runs/lobby-e2e-20260718-023254-8a370673/manifest.json` | 34804 / 1960 | 6,459,392 / 6,369,280 B | 32,768 / 8,192 B |
| AddressSanitizer | `build/windows-asan/lobby-e2e-long-lived-runs/lobby-e2e-20260718-023307-72296c28/manifest.json` | 28968 / 35316 | 99,549,184 / 81,166,336 B | 6,832,128 / 3,944,448 B |

Memory is sampled through Windows process working-set counters every 50 ms, with at most 4,096
retained samples and a fail-closed 512 MiB cap per child. The long-lived plateau check ignores the
first 32 warm-up cycles and bounds the maximum-minus-minimum end working set over cycles 33-40 to
16,777,216 bytes per role; every final range above is below that threshold. This is bounded evidence
for this exact create/search/join/update/leave/destroy workload, not proof that memory cannot grow in
other workloads or over an unbounded lifetime.

The shared-SMB [two-machine SDK harness](ror2-two-machine-sdk-harness.md) has 19/19 simulated-file
tests passing. Its schema-v2 protocol rejects two labels backed by the same session-scoped Windows
installation proof, pins the exact harness hash, and binds pre/post node/DLL provenance through the
claim, state, evidence manifest, and result. A run on two physical Windows PCs remains pending and
is not represented as game runtime evidence.

The primary build and test commands are:

```powershell
$cmake = 'C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
$ctest = 'C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\ctest.exe'

& $cmake -S . -B build/windows-debug -G 'Visual Studio 18 2026' -A x64 -DBUILD_TESTING=ON
& $cmake --build build/windows-debug --config Debug --parallel
& $ctest --test-dir build/windows-debug -C Debug --output-on-failure
& $ctest --test-dir build/windows-debug -C Debug -R '^lobby_e2e$' --repeat until-fail:10 --output-on-failure
```

The final command repeats a CTest that itself runs ten fresh process pairs, for 100 pairs total.
Only the newest 5 finalized suites x 10 runs are retained by the evidence policy; another
controller's active or unfinalized directory is never selected for pruning.

## Trace-proxy evidence

[`tools/eos_trace_proxy`](../../tools/eos_trace_proxy) builds a separate Windows x64 forwarding
diagnostic DLL. Against the signed 672-export native DLL, static PE verification reports exact
672/672 name-and-ordinal parity, no missing or extra exports, no routing or manifest errors, and no
untraced named or ordinal export. Of those routes, 106 have detailed structured wrappers and 566 use
privacy-safe call-only trampolines; all 57 legacy names absent from the current headers are covered.

The exact Release proxy deployed for M1 has SHA-256
`EABE752DE4110B827C325101A82831607C5190F42A01808AB0A3E736131EAD64`. Its capture-time exact-build
directory recorded 4/4 tests and verifies 672/672 original names and ordinals, 106 detailed wrappers,
566 privacy-safe generic call wrappers, and zero missing, extra, misrouted, or untraced exports. The
subsequently added independent-capture merger test passes directly and is registered for future
reconfigured CTest builds; it was not part of that immutable 4-test capture-time suite.

Two authorized captures were completed against the genuine SDK and then the install was restored:

| Capture | Trace bytes / SHA-256 | Events | Deferred async callbacks | Salient observed path |
|---|---|---:|---:|---|
| `m1-runtime-01` | 44,345,713 / `BF8DC4834D4154211F33BA8EE0C2DF018D3DD49DD0EB2D030C6ABA1C4C1AA9B6` | 92,120 | 22/22 after API return | create v9, update, public permission, details/attributes, P2P registration/receive, game start, leave |
| `m1-runtime-02` | 8,305,683 / `60C0D0D03E98C2EFCBD2BAAEC96041424D79B2A7D94CBC35B87545124401D90D` | 17,320 | 8/8 after API return | create v9, update, details, equality filters, Find, six copied search results, leave |

Both traces close through `EOS_Platform_Release` and `EOS_Shutdown`. Across the captures, observed
attribute keys include `_ds`, `_map`, `_mh`, `_pw`, `_svgm`, `_svmpl`, `_svnm`, `_svplc`, `_svtags`,
`build_id`, `player_count`, `rulebook`, `server_id`, `total_max_players`, and `v`; values remain
redacted. Run 02's search used equality comparison (`0`) for `build_id` and `_mh`, completed
`EOS_LobbySearch_Find` successfully, returned count six, and copied indices zero through five. RoR2
still displayed zero Lobbies. That places the observation after successful EOS enumeration and is
consistent with later game-side processing, filtering, or rendering, but does not establish that a
candidate matched RoR2's complete criteria or was joinable.

The compact schema-v2 compatibility manifest has SHA-256
`E81A1CD1D08A57852ADB41D708865E2E75978F1F62EF4C377C3F7F572589C224`; its two checked summary inputs
have SHA-256 `6A5E2C204291E46E5B7978B5A6D844A6B97B161E6DD20CB62C213856DB7E2CB6` and
`47D43BD6B82A2BF2601A689B63BAD552FDFBC8EDE7553B03CEFA34B62E33FD50`. Regeneration is byte-identical,
and the independent-union tests reject mismatched namespaces, duplicated capture IDs, tampered input
hashes, or attempts to compare pseudonyms across captures.

The captures use distinct run and HMAC identity namespaces. Their machine-readable aggregation is a
set union of independent sessions: ordering and callback correlation are per capture only, and PUID
or Lobby pseudonyms are never compared across captures. A future paired M6 capture will give both
processes one fresh 256-bit HMAC key and run ID plus distinct `host`/`client` IDs. Only such a paired
capture can make `authoritative_pairing_ready` true and prove a shared Lobby/roster.

The first same-PC M6 deployment used the 407,552-byte proxy
`66F46041DBB6D44A68848C2A283113BFF498037C14379CDE91E788C35D987655`, the 1,080,320-byte emulator
`595D9B877936D34517D3BB88AF26604EDA7A956E95E26653DB3937D37A792ABF`, and the 165,888-byte launcher
`E9E15967A61C0204116F41D02876A731024A90607D6A844F38DD4BF14D8875CD`. It is retained only as a failed
diagnostic artifact at
[`m6-same-pc-01`](../../artifacts/authorized-ror2/steam-21587608/m6-same-pc-01/audit/final-manifest.json):
its final manifest keeps every DoD point unproven.

That run established the exact game-side failure. `LobbyUserList.RebuildPlayers` adds an open-player
slot and supplies a default `PlatformID`; RoR2 converts it with
`EOS_ProductUserId_FromString(nullptr)` before using the result as an avatar-cache dictionary key.
The genuine SDK canonicalizes null to the same valid empty-ID sentinel as `""`, whereas the deployed
emulator returned null. `Dictionary.ContainsKey(null)` therefore raised `ArgumentNullException`
during `OnLobbyCreated`. The managed exception crossed `EOS_Platform_Tick` as Windows structured
unwinding; `/EHsc` skipped the callback scheduler, platform recursion guard, and proxy Tick-scope
cleanup. Later Ticks became no-ops, stranding the already-submitted public `UpdateLobby` callback and
subsequent search work. Both instances had EOS crossplay enabled, so the immutable Friends Only label
and empty game browser were downstream symptoms, not a crossplay-selection failure.

The replacement M6 candidate canonicalizes the null ID, releases callback/frame leases, carries
queued work, restores every Tick guard, and only then rethrows a C++ or Windows structured exception.
The 453,120-byte hybrid proxy has SHA-256
`18E56D09BBC42F7016304D1A98A3CB4BA352EEEA4C02B240F7BDA85C1EA2EC0E`; it is built against the exact
1,114,624-byte Release emulator
`714F714648FC7CA222F01ED32E6B5C99E6703948460896780937CC4753E4A5AA` and passes 638/638 export
parity plus 6/6 proxy tests. The reproducible 181,248-byte direct launcher has SHA-256
`D2F0321B34518533743322C057704403881F8B00874260A443A65086560A8FA2`; its contract test passes 1/1.
It owns the exact `-screen-fullscreen 0 -screen-width 1280 -screen-height 720 --enableCrossplay
-monitor 2` sequence and rejects complete caller fullscreen, width, height, crossplay, or monitor
override tokens case-insensitively. It requires Per-Monitor-V2 DPI awareness and exactly one enabled
non-primary monitor, retains and revalidates each child handle/image, and labels the windows
`Risk of Rain 2 [HOST]` and `Risk of Rain 2 [CLIENT]`. Maintenance is non-activating and positioning
is synchronous. Before recording a successful launch it fails closed unless both current HWNDs have
an exact 1280x720 client, both client corners inside the selected work area, and the selected
`HMONITOR`. The controller accepts only structurally validated 1280x720 PNG evidence within bounded
file/count/aggregate limits and hashes the validated bytes, while explicitly making no claim about
the depicted UI state. These remain readiness results until a fresh game-runtime capture closes the
M6 lifecycle.

## Remaining external validation

Official-install verification and the authorized single-instance portion of the genuine-SDK M1
capture are complete. M1 overall remains partial: no paired Join/host-close workflow was observed,
and 566 generic wrappers establish call entry only rather than argument/result/callback detail.
The remaining game-level work is:

1. Deploy a proxy built against the exact Release emulator surface, keeping the emulator as its
   isolated forwarded DLL, and launch host/client directly from the game executable on monitor 2.
2. Give the two game processes distinct persistent profile/config/run directories but one fresh proxy
   run/HMAC namespace. Require stable distinct PUIDs; Find and copy the exact target Lobby; verify its
   Lobby ID, owner PUID A, maximum capacity/available slots, permission, and required public
   attribute keys plus shared-HMAC value equality; then require join, identical two-member rosters,
   applicable notifications, client leave, and host teardown/withdrawal.
3. Repeat that complete lifecycle ten consecutive times without restarting Windows and retain a
   per-cycle evidence manifest. Every async completion must correlate to an initiating call and occur
   after its API return inside a later `EOS_Platform_Tick` scope in that process, with zero early,
   same-call-stack, or unmatched callbacks. The manifest must distinguish no crash/deadlock and
   bounded observed resource growth from stronger claims that a Release run cannot prove, such as
   absence of every UAF or mathematically unbounded growth.
4. Restore the official game directory to the genuine Epic-signed SDK and verify its hash/signature.
5. When a second physical PC becomes available, run M5 with the hardened schema-v2 coordinator. It is
   skipped for now, not passed.

RoR2 did not call `EOS_Lobby_DestroyLobby` in either genuine capture; an owner exits through
`LeaveLobby`. Successful owner leave plus withdrawal/absence is useful supplemental teardown evidence,
but it does not satisfy DoD point 10, which explicitly requires A to destroy. Unless M6 observes an
`EOS_Lobby_DestroyLobby` success in every cycle or the user revises that acceptance criterion, the
game run can be at most 12/13 and point 10 must remain unexercised. Gameplay transport and entering a
run remain outside this Lobby milestone.

Current status: **SDK harness passes; official single-instance M1 capture observed; paired ten-cycle
same-PC M6 and physical two-PC M5 are not yet complete**.
