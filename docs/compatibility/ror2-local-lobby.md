# Risk of Rain 2 and the local Lobby

What Risk of Rain 2 asks of the EOS Lobby interface, and what this library guarantees in answer. How to
set the game up is in [Per-game setup](../../wiki/users/games.qmd).

The game facts below come from the Steam version, build `21587608`, which ships EOS SDK
`1.16.1-27379709`. A part of them was read from traces of the genuine SDK, a part from the game's files.
The Epic Games Store version was not looked at. The machine-readable inventory is
[`ror2-eos-api.json`](ror2-eos-api.json): functions, API versions, result codes, and the keys and types of
attributes. It is a union of independent single-player traces, so it says nothing about the order of
events between two players. [`tools/eos_trace_proxy`](../../tools/eos_trace_proxy) makes such traces.

## What the game asks for

The managed wrapper has 615 EOS P/Invoke rows and 613 unique entry points; `EOS_Auth_Login` and
`EOS_Platform_Create` stand there twice. No native module imports EOS. This library exports 638
functions, and all 613 are among them. The genuine SDK of that version has 672 named exports.
`tools/inspect_game.py --portable-census-out` writes the full list for any installation.

Seen in the traces of the genuine SDK:

- `EOS_Lobby_CreateLobby` is called with API version 9, capacity four,
  `PermissionLevel = JoinViaPresence`, presence enabled and invites enabled. When the player selects
  Public, the game calls `EOS_LobbyModification_SetPermissionLevel` with `PublicAdvertised`.
- A search has `MaxResults = 50` and equality filters on `_mh` and `build_id`, and then calls Find, the
  result count and the copy of each result. The game can show an empty list although the SDK returned
  lobbies, which suggests that it filters again by itself.
- The game registers the notifications for lobby update, join accepted, invite received and invite
  accepted. It did not register member update or member status.
- The attribute keys are `_ds`, `_map`, `_mh`, `_pw`, `_svgm`, `_svmpl`, `_svnm`, `_svplc`, `_svtags`,
  `build_id`, `player_count`, `rulebook`, `server_id`, `total_max_players` and `v`.
- The owner leaves with `EOS_Lobby_LeaveLobby`. The game was not seen to call `EOS_Lobby_DestroyLobby`.

Read from the managed code of another copy of the game, and so only a guide:

- `EOS_Lobby_JoinLobby` version 4 with a details handle rather than `JoinLobbyById`, the P2P socket name
  `RoR2EOS`, the bucket `gbx_internal`, and a search with `MaxResults = 1` for a lobby id from the
  clipboard.

**The empty product user id.** `LobbyUserList.RebuildPlayers` adds a slot for an open player, and the game
converts its missing id with `EOS_ProductUserId_FromString(nullptr)`. The result is a key of its avatar
cache. The genuine SDK answers with the same valid empty id as for `""`. An answer of null makes
`Dictionary.ContainsKey` throw `ArgumentNullException` inside `OnLobbyCreated`, and that exception leaves
`EOS_Platform_Tick` as a Windows structured exception. This library answers with the empty id. Its tick also
releases its leases, keeps queued work and restores its guards when a game's callback throws, and then
rethrows.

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

For two copies on one PC, put this in the host directory's `eosr.json`; in the client copy,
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
target list even when adapter enumeration fails. A caller-selected `product_user_id` is
explicitly rejected because it cannot pass the authenticated key proof. A `log_path` filename is
also rejected rather than misread as a directory; use `trace_level` plus `trace_dir` (or a
launcher-owned `EOSR_RUN_DIR`). Rejected compatibility fields produce structured config diagnostics.

At platform startup the EOS log emits one line with the exact source/build ID,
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
- the game's change of permission is covered by a test: a lobby with the initial `JoinViaPresence` is
  absent from ordinary search until an owner modification makes it `PublicAdvertised`;
  presence-enabled state is preserved through wire snapshots and `CopyInfo`;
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

The fault cases use genuine serialized exchanges: duplicate accepted joins remain one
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

## Automated tests

`lobby_e2e` runs ten fresh pairs of processes. Each pair loads the built library, creates and finds a
Lobby, joins, agrees on the two members, leaves and destroys. A second target keeps one pair and its
platform alive for 40 such cycles.

The controller requires contiguous event numbers, the exact Lobby ID on every Lobby event, and success
from every callback. The host's events have to be:

`create callback -> update callback -> JOINED status notification -> member-update notification -> LEFT status notification -> destroy callback`

The client's events have a fixed start and end, with two allowed orders in the middle:

`JOINED status notification -> join callback -> lobby-update notification -> (member-update notification -> update callback | update callback -> member-update notification) -> lobby-update notification -> leave callback`

This is the order that this library's tests ask for. It is no claim about the genuine SDK or the game.
Every implemented option layout from `1..LATEST` is accepted, Create version 9 and Join version 4
included, while zero and future layouts fail in their documented safe shape. The same holds for the nested
`EOS_Lobby_LocalRTCOptions`, which exists from Create version 6, Join version 3, JoinById version 1 and
JoinRTCRoom version 1.

The verdict comes only after both processes have ended and all their output is read, so a late duplicate
callback fails the run. A run can keep its config, runtime, trace and output files with a manifest of
their sizes and SHA-256 hashes. At most five suites of ten runs are kept, and a running suite is never
removed by another one.

Memory is sampled every 50 ms with a cap of 512 MiB for each process. The long run leaves out the first 32
cycles and allows the resident memory at the end of cycles 33 to 40 to differ by at most 16 MiB. That
bounds this workload only.

The [two-machine harness](ror2-two-machine-sdk-harness.md) does the same between two Windows PCs.

```powershell
cmake -S . -B build/windows-debug -A x64 -DBUILD_TESTING=ON
cmake --build build/windows-debug --config Debug --parallel
ctest --test-dir build/windows-debug -C Debug --output-on-failure
ctest --test-dir build/windows-debug -C Debug -R '^lobby_e2e$' --repeat until-fail:10 --output-on-failure
```
