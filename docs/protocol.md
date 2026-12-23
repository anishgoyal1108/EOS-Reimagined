# Portable authenticated mesh protocol

This page describes the protocol emitted by the portable implementation in `src/net`. It is not the
recovered protobuf protocol documented under `wiki/developers/internals/protocol.qmd`.
The current portable wire version is 5; it is bound into the authenticated handshake, so another
version cannot silently downgrade or exchange application frames.

## Identity, discovery, and startup evidence

Each emulator profile is a persistent X25519 key. Its 32-lowercase-hex Product User ID is derived
from the public key plus Product, Sandbox, and Deployment IDs; its Epic-account-like ID is derived
from the same public key without the title context. A peer recomputes both IDs from the static key
proved by the handshake. Envelope claims never select the identity attributed to a connection.
These are self-issued emulator identities: they prove possession of a profile key, not ownership of
an Epic account or game license.

An instance takes the first free UDP discovery port in the configured inclusive range, which is
55789-55798 by default, and a TCP listen port: any free one, or the configured `mesh_port`, else one
of the 15 after it, else any free one. Every two seconds it sends a plaintext `net_advertise` hint
to each configured broadcast target and discovery port. The hint grants no trust and cannot refresh
peer liveness; it can only initiate a TCP connection whose handshake must authenticate
independently. Discovery envelopes and their nested advertisement payloads must be fully consumed,
agree on Product User ID and Product ID, use broadcast routing, and name a nonzero TCP port.

The periodic advertisement is also sent separately to each established peer over its sealed TCP
channel. Those authenticated copies refresh liveness and carry the UDP destination port; independent
sends ensure one backpressured peer cannot suppress every healthy peer's keepalive.

Lifecycle tracing records both endpoints exactly:

- `net/listen` has the chosen discovery `port`, `port_first`, and `port_last`.
- `net/mesh_listen` has the TCP mesh `port`. When a configured port was taken it also has that port as
  `port_first` and the reason `configured_port_taken`.

Separate records avoid duplicate JSON keys and make the two meanings of `port` unambiguous.

## Authenticated TCP mesh

After discovery the lower derived Product User ID dials and the higher accepts. The higher answers
each advertisement of a lower ID it is not connected to with one of its own, sent to that address
only, so two games that start together need not wait for the next interval. A peer seed with a port
is dialed without discovery and with no expected ID, whichever ID is lower; that dial is repeated
every two seconds while the peer proved there is not connected or is silent. The game's own
address ends as `own_identity` and is not dialed again.

Two connections can therefore exist for a moment, and the lower ID decides which one stays: it adopts
the first whose key is proved and closes the others. The higher ID adopts a proved connection only
once a sealed frame has arrived on it, which the lower ID's advertisement on adoption always provides.
Every connection begins with standards-exact `Noise_XX_25519_ChaChaPoly_SHA256`. The Noise prologue
binds the wire version and Product, Sandbox, and Deployment IDs, so a different version or title
cannot finish the handshake. Both static keys are encrypted during XX and possession of each private
key is proved. A second connection for an already-adopted identity is refused while the first is live.

A connection can die without either system noticing, for example when a machine loses power. A peer
is silent when nothing has arrived from it for ten seconds and nothing waits to be read. The side
that finds a connected peer silent dials it again, on its advertisement or at its configured address,
and a new connection that proves the same key replaces the silent one: `peer_disconnected` for the
old one reaches every listener before `peer_connected` for the new one. A higher ID whose old
connection is not silent yet holds the new one until the old one ends, falls silent, or is heard from
again, which refuses the new one. A silent peer nobody can reach leaves after the peer timeout.

Handshake and transport messages use a four-byte big-endian length prefix. After `Split`, each TCP
envelope is ChaCha20-Poly1305 sealed with the prefix as associated data and a strictly increasing
directional counter as the nonce. Authentication failure, replay/reordering, malformed framing, or
counter exhaustion ends the connection. The router overwrites an inbound envelope's `source_id`
with the Product User ID recomputed from that connection's authenticated key, and dispatches only
messages whose explicit Product ID is local (the legacy empty field is accepted because Noise has
already bound the connection to the title) and whose destination is either local or broadcast.

`net_advertise` is consumed by the transport. `peer_connected` and `peer_disconnected` are synthesized
only after authenticated adoption or removal; copies supplied over either the remote wire or local
self route never reach interface listeners. Envelope and transport-control payload decoders require
exact input consumption.

When a transport becomes terminal, it is quarantined from unicast, broadcast, and datagram traffic
before one bounded final receive snapshot. Accepted stream and datagram messages carry per-source
dispatch leases, so disconnect cleanup cannot overtake them under reentrant sends or ticks. A
disconnect fires once after the source's leases retire; the identity remains reserved throughout its
listener chain, and a stop/restart epoch cancels every remaining old-generation listener and frame.
An EOF backlog larger than the per-tick frame budget drains from the finite buffer on later ticks.

## Authenticated UDP data

Unreliable P2P payloads use keys derived separately from the final secret Noise chaining key. A
datagram is `[kind][u32 key tag][u64 sequence][sealed payload]`; sender ID, destination ID, and
sequence are authenticated associated data. A 64-packet sliding replay window is spent only after
authentication succeeds. The destination IP comes from the authenticated TCP connection and the UDP
port comes from the peer's sealed mesh advertisement. Invalid datagrams are dropped without tearing
down the TCP session. Reliable P2P payloads and control/state traffic use the TCP mesh.

## Lobby transactions and replay safety

Search responses contain owner, capacity/occupancy, flags, and public Lobby attributes only. They do
not expose the roster, member attributes, or private Lobby attributes. Full snapshots are delivered
only after an authorized join and carry a monotonic Lobby revision, a per-member revision, and the
presence/migration/RTC/join-by-ID state copied by the public EOS details API.

Invite and presence proofs are not implemented. Consequently, invite-only and
join-via-presence Lobbies are neither advertised nor returned by any search a game starts, and new
unauthorized details-handle admissions plus every `JoinLobbyById` attempt fail closed for them.
There is one exception. When the player accepts a join outside the game, the target-user search and
the details-handle join that follow carry `by_accept`, and the host answers and admits them for a
join-via-presence Lobby; an invite-only Lobby stays closed. `by_accept` is the authenticated peer's
own claim, not a proof: a modified peer can set it. A search with `by_accept` and no target user is
malformed, and `by_accept` does not open a by-ID join.
A Session carries no such mark: its host answers every search with its public and join-via-presence
Sessions. An invite-only Session is in no answer, and its host refuses a join request from a player
who is not registered in it, also when that player knows the Session ID. It also refuses a new player
while a match runs without join in progress, and once the match has ended.
A Session attribute that the game does not advertise stays with its host: no search answer and no update
to the members carries it, and no other machine finds the Session by it.
A join by a peer's join string sends nothing: it uses the presence that peer last sent.
An already-seated details-handle member remains idempotently successful. The by-ID probe
fan-out is eligible only for a public-advertised Lobby whose host explicitly enabled join-by-ID;
knowing a restricted Lobby ID is not treated as authorization.

Private Lobby and local-member attributes are process-local overlays. Search, probe, admission, and
authoritative update payloads carry only public attributes; a member's private values are never sent
to the host or another member. The initiating process merges its overlays only into local details.
For a non-owner member update, it commits its own local private deltas only after the corresponding
authenticated public update succeeds. Moving a key between public and private visibility removes it
from the other store.
Modification handles stage dirty scalar fields and per-key deltas, then recheck ownership and rebase
those deltas on current state at `UpdateLobby`; a local membership epoch prevents a stale handle from
crossing same-ID recreation. Only one unresolved member update is admitted per membership.

Join, leave, and member-update requests carry a nonzero request ID stable across retries. Response
caches are keyed by the authenticated connection source plus request ID and retain the exact request
bytes; repeating the same bytes returns the original verdict, while reusing an ID with different
bytes fails closed. Each cache family retains at most 256 entries globally and 32 per authenticated
peer and is purged for a disconnected peer. One connection-scoped 256-ID sliding mutation window is
shared by all three operations and remains after cache eviction: modest cross-Lobby and
cross-operation reordering is accepted, but a reserved ID or an ID below the retained floor cannot
mutate state again through a different operation. Malformed requests and requests for a nonexistent
or wrong-incarnation Lobby do not consume the window. Once an authenticated peer targets a currently
hosted matching incarnation, the ID is reserved before any state-dependent verdict, so eviction
cannot turn a cached failure into a later success. Disconnect resets the bounded window.

A newly admitted member is provisional at the authority, bound to the authenticated source,
request ID, Lobby incarnation, and exact member revision. The client installs the signed snapshot in
a hidden admitting state, then retries a request-bound admission ACK every 250 ms. Synchronous Lobby
APIs and notifications cannot expose that state. Only the authority's matching ACK echo (or a valid
signed authority handoff) commits it and makes the deferred join callback eligible, so
`EOS_Success` means both endpoints agree that the seat is committed. Duplicate ACKs are idempotent,
and the admission proof stays sticky across later owner cycles. The client waits up to 6 seconds for
the echo and then starts a retrying idempotent Leave. A disconnected authority is not sent or marked
as contacted; when the selected authority reconnects, an already-retained or newly received signed
handoff/ACK proof is usable before any cleanup Leave is accepted into that authority's transport.
Once a cleanup Leave has entered the current authority's transport, Success remains blocked while
that identity owns the Lobby. A removal/absence response completes cleanup as `EOS_TimedOut`, while
a signed transition away makes the old Leave non-executable and may restore Success. Exact Leave
success, a signed current-authority
roster that omits the member, or an authenticated terminal proves removal. A predecessor disconnect
alone is not proof because it may already have handed the Lobby to a successor. After a bounded
5-second cleanup window the callback reports `EOS_TimedOut`; if proof is still missing, the exact
incarnation remains game-invisible and same-ID-blocking in a bounded quarantine. A persistent
round-robin cursor retries cleanup every 5 seconds (at most 16 records per frame) until late absence,
terminal, or exact Leave success converges it, without firing another game callback or notification;
a handoff normally retargets cleanup, while self-promotion closes the hidden seat internally.
The host's 12-second lease removes only the still matching unacknowledged seat, advances the Lobby
revision, and broadcasts the corrected roster.
If the predecessor's handoff is itself permanently lost and that predecessor never returns, the
successor identity is not portable authority proof. The exact record therefore remains quarantined
and same-ID-blocking rather than guessing an heir or erasing a possibly live seat; closing that case
requires a future transferable-handoff proof in the wire protocol.
An authenticated matching current-revision member update is also proof that the admitted snapshot
was installed and retires the provisional seat.
Graceful owner leave and promotion return `EOS_AlreadyPending` while any admission is provisional,
because the host-local admission token cannot be transferred safely.

Authenticated snapshots and terminals from a possible future authority may overtake the predecessor's
signed handoff in transport order. They are retained but cannot mutate the Lobby until the validated
owner chain selects that source. Retention is bounded to 16 distinct snapshot revisions per source
per Lobby, plus the newest terminal. Equal-revision snapshots must be exact wire matches; a divergent
same-revision candidate or a seventeenth candidate records the source high-water mark and fails
closed. Recovery requires a valid direct record from the selected current authority strictly newer
than the complete retained/overflow high-water mark. A direct owner-changing response must likewise
come from the expected current authority and advance the revision; an ordinary `JoinLobby`
same-revision response must exactly match the authenticated details/search summary, including owner.

Member updates name the Lobby and member revisions the caller observed. The authority accepts only
the current member revision and permits only one unresolved update for that membership at a time,
including across an owner promotion. It advances the authoritative revision and returns the accepted
snapshot before the client's deferred completion is eligible. This makes a retry harmless and
prevents a delayed U1 from overwriting U2. Leave uses the same acknowledged, retryable transaction
shape, so an old leave from before a rejoin cannot remove the new membership. Each new hosting tenure
records its first authoritative revision; a Leave prepared below that boundary is rejected with the
current snapshot, preventing an A-to-B-to-A owner cycle from executing A's old cleanup against the
later seat even if its member revision happens to match. A current-owner
NotFound response may remove a local leave ghost only when its signed exact-incarnation snapshot
proves the local member absent. Ordinary request retries occur every 250 ms and time out after 5
seconds.

Explicit `DestroyLobby` is terminal and never invokes host migration. A graceful owner `LeaveLobby`
may publish an owner-signed handoff when migration is enabled and no admission is provisional;
`PromoteMember` uses the same signed authority chain. An abrupt owner disconnect has no such signed
handoff and therefore closes the cached Lobby fail-closed instead of electing a host locally.

Lobby fan-out currently submits one unicast per member and does not retry a local router
queue-capacity rejection. Once a terminal or snapshot frame is accepted by the authenticated TCP
queue, transport delivery is reliable, but a rejected Destroy/Kick/Update send can leave that member
with stale local state until a later authoritative interaction or disconnect. Healthy-queue E2E and
fault-ordering tests cover accepted frames; they do not establish atomic fan-out under local output
backpressure.

Every interface payload decoder requires exact end-of-input before it mutates state. Lobby wire
collections additionally cap members, Lobby attributes, member attributes, and unique search keys at
64, search results at 200, and identifiers and attribute keys at their vendored EOS limits. A string
value holds at most 8,192 bytes, the string values of one Lobby 128 KiB and those of one member 32 KiB,
so every Lobby snapshot fits one frame. A search answer stops at 2 MiB of rows.

A Session string value has the same limit of 8,192 bytes, and a Session that breaks it is not taken from
a peer. An answer to a Session search holds 2 MiB of rows too: a Session that does not fit is left out,
and smaller ones after it still go.

## Hard resource and work bounds

The router enforces these limits before retaining bytes or admitting more work:

| Resource | Bound |
|---|---:|
| Accepted ciphertext frame body | 4 MiB |
| Retained output for one established peer | 4 MiB |
| Retained output for one handshake | 64 KiB |
| Retained self-route output | one maximum frame (4 MiB + prefix) |
| Aggregate retained established/handshake/self output | 16 MiB |
| Authenticated live peers | 64 |
| Concurrent handshakes | 32 |
| Concurrent nonblocking dials | 64 |
| Discovery ports / explicit targets | 64 / 64 |
| Accepted sockets per tick | 64 |
| UDP datagrams drained per tick | 256 |
| Bytes / read calls from one stream per tick | 256 KiB / 256 |
| Frames decoded from one stream per tick | 1,024 |
| Bytes / send calls in one queue flush | 256 KiB / 64 |

The self sender is nonblocking. Capacity is checked before sealing a remote frame because sealing
advances that channel's authenticated counter; rejecting it afterwards would skip a nonce and
desynchronize the peer. A queue-capacity rejection leaves the healthy connection intact. An
authenticated connection is not announced to interfaces until its mandatory sealed transport
advertisement has been accepted into the bounded queue. A single router-level broadcast envelope
preflights every recipient's per-peer capacity and the aggregate fan-out before sealing any copy, so
that operation cannot advance only some channels. Lobby fan-out is instead a series of separate
unicasts and has the limitation described above.

Listener registration also carries a quiescence lease. Dispatch snapshots registrations and invokes
callbacks without holding the registry mutex. Unregister retires the registration, prevents any new
callback from starting, and waits for callbacks already in flight; self-unregister and removing a
later listener from inside an earlier callback are safe.

The P2P interface caps socket IDs at 32 per remote and 2,048 aggregate. Even when the EOS-visible
queue setting is zero/unlimited, incoming and delayed queues retain at most 4 MiB and 4,096 packets
each; pending connection events, overflow records, and notification fan-out attempts are each capped
at 4,096.

`SendPacket` on an open connection returns `EOS_LimitExceeded` when the peer's output queue has no
room, and the packet is not sent. What waited for a connection to open and does not fit then stays
held in order; it is tried again on every tick, and until it is gone a reliable packet is refused. A
connect request or answer that did not fit goes out before any of it. Closing the connection drops
what is still held.

A close that did not fit is sent again on every tick, before anything else under that socket name. The
game has heard its closed event by then; a connection it opens anew under the name asks after the old
close is out. Until then whatever the peer says under the name is ignored. The close is given up when
the peer closes too or joins the mesh again, after the peer timeout, or when the game opens another
connection and all 32 socket IDs of the peer are taken.

When a peer leaves the mesh, its open P2P connections are interrupted and stay for the peer timeout,
with their unread and unsent packets. When it is back, both sides send a connect request for each
connection they still hold; a request that meets a pending one is the answer, and both report a
reconnection. A game that restarted holds none, so there the request is a new one it has to accept,
by `AcceptConnection` or by sending. A connection nobody confirmed in that time is reported closed
and its packets are dropped. The time counts only while the game ticks, at most a second a tick. A
request the game had not accepted is forgotten without a notification.

Callback management separately caps retained one-shot completions, live notification
registrations, and queued notification deliveries at 4,096 each. Lobby retains at most 4,096 pending
plus quarantined join operations. Hidden quarantines retry at 5-second intervals with at most 16
records serviced in one frame. Future-authority retention is capped at 16 snapshot revisions per
source per Lobby, plus one newest terminal per source; overflow records only a high-water revision
until a strictly newer direct authority record repairs the stream.

At the exported ABI boundary, SDK-harness unit regressions cover callback-admission backpressure and
rollback for Lobby, Sessions, Presence, Auth, Connect, and P2P. In the tested paths, a drop-newest
completion does not leave its tentative state, pending network work, or query cache committed, and a
fresh operation can be admitted after retained work drains. This is implementation-test evidence,
not a real-game runtime observation.
