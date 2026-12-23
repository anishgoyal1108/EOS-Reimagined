# EOS API trace proxy (Phase 1 diagnostic tool)

This isolated Windows x64 tool builds a proxy named `EOSSDK-Win64-Shipping.dll`. It forwards the genuine EOS SDK ABI to a DLL named `EOSSDKOriginal.dll` and records calls to every named export in the selected export inventory as JSON Lines. Lobby-family calls additionally record structured inputs, synchronous results, asynchronous completions, and notification delivery. It does not emulate EOS, alter return values, launch a game, or contact a service itself.

## Authorization boundary

Do not deploy or run this proxy until all of these are true:

1. The game installation is legitimately owned and was verified by its official launcher.
2. The genuine EOS DLL came from that verified installation, not a download or an unverified standalone tree.
3. The game owner explicitly authorizes the manual diagnostic launch.
4. A backup and restore plan exists, and the capture is limited to a private/local diagnostic session.

The scripts only read files or build the proxy. They never launch Risk of Rain 2, edit a game directory, rename a DLL, or bypass a launcher/anti-cheat mechanism. Deployment and launch are deliberately manual. If the launcher or anti-cheat rejects a modified DLL layout, stop and restore the installation; do not attempt a bypass.

## What is traced

The proxy wraps every vendored `EOS_Lobby*`, `EOS_LobbySearch*`, `EOS_LobbyDetails*`, and `EOS_LobbyModification*` export. Structured fields cover:

- lobby creation, update, destruction, joining, leaving, and details handles;
- search criteria, operators, find callbacks, result counts, and result copies;
- lobby/member attribute keys, types, visibility, and run-keyed equality digests (raw values are
  always redacted);
- lobby/member counts and pseudonymous member identities;
- lobby update, member update, and member status notification registration, delivery, and removal;
- modification/details/search handle release order.

It also provides detailed wrappers for every vendored `EOS_Platform_Get*Interface` call plus
`EOS_Platform_Tick`, platform release, and SDK shutdown. Interface acquisition, callback delivery
inside a Tick, and callback-registry cleanup are therefore ordered in the same log.

Every other named function uses a generated Windows x64 trampoline. The trampoline records only the symbol name, never inspects arguments, preserves the ABI argument registers and caller stack, resolves the export from the absolute-loaded genuine DLL, and tail-jumps to it. The same argument-opaque route is used for legacy/original-only names that are absent from the vendored headers; no function signature is guessed. Thus non-Lobby calls are discoverable without logging potentially secret inputs or changing their return path. Only genuinely unnamed ordinal exports lack a usable name and remain native PE forwarders; those are explicitly counted as untraced in the export and compatibility manifests.

`wrapped_exports.txt` is the detailed-wrapper list, not the full call-trace list. With no reference DLL, the generator derives the inventory from the headers; the current header-derived inventory contains 636 named, call-routed exports: 109 detailed wrappers and 527 generic call-only trampolines. With the launcher DLL whose export table contains 672 names, the reference-derived inventory instead contains exactly those 672 name/ordinal pairs: 107 available detailed wrappers and 565 generic call-only trampolines, including all 57 legacy names absent from the current headers. All 672 record call entry; only the detailed wrappers decode selected arguments, synchronous results, callbacks, or notifications.

When built against a genuine DLL, named exports, unnamed ordinal exports, and ordinals are preserved exactly. The PE reader inventories all names in an alias group, but MSVC `link.exe` cannot emit multiple names at one ordinal. If an original contains such aliases, configuration fails explicitly instead of producing a proxy that could falsely pass parity.

Each JSONL record contains `time_us`, `pid`, `thread`, `order`, `run_id`, `instance_id`,
`identity_namespace`, `pairing_ready`, `event_id`, `correlation_id`, `direction`, `function`,
`ApiVersion`, `local_user`, `tick_order`, `request_order`, `result`, and a `safe` object. Tokens,
credentials, attribute values, invite payloads, connection strings, raw Product User IDs, and
opaque handle addresses are never logged.

Authoritative paired capture is opt-in. Before either process loads the proxy, give both processes
the same safe run label and fresh 256-bit identity key, and give each a distinct instance label:

```powershell
$bytes = [byte[]]::new(32)
[Security.Cryptography.RandomNumberGenerator]::Fill($bytes)
$env:EOS_TRACE_PROXY_IDENTITY_KEY = [Convert]::ToHexString($bytes).ToLowerInvariant()
$env:EOS_TRACE_PROXY_RUN_ID = 'ror2-lobby-20260717-01'
$env:EOS_TRACE_PROXY_INSTANCE_ID = 'host' # use 'client' in the other process
```

`EOS_TRACE_PROXY_RUN_ID` and `EOS_TRACE_PROXY_INSTANCE_ID` accept 1-64 ASCII letters, digits,
periods, underscores, or hyphens. `EOS_TRACE_PROXY_IDENTITY_KEY` must be exactly 64 hexadecimal
characters and must be unique to the capture. Never paste the key into an artifact or command
transcript. The proxy uses HMAC-SHA-256 with that key and run label to create run-scoped PUID and
lobby pseudonyms. It serializes a Product User ID through the genuine colocated
`EOS_ProductUserId_ToString` entry point before hashing it, so the same user has the same safe token
in both processes even when its opaque handle address differs. `identity_namespace` proves the two
logs used the same run/key namespace without revealing the key.

Every event then has a globally unique `<run>/<instance>:<order>` `event_id`. Calls use their event
ID as `correlation_id`; their return, callback, and notification records reuse that correlation.
If any pairing setting is absent or invalid, the proxy marks `pairing_ready:false`, uses
process-scoped fallback pseudonyms, and the summarizer refuses to treat multiple such traces as a
pair.

### M6 correlation fields

Search calls carry a privacy-safe `search_handle`. A successful result copy binds that search and
index to a privacy-safe `details_handle`; successful `EOS_LobbyDetails_CopyInfo` then binds the
details handle to the run-keyed Lobby ID. Later info, attribute, member-count, member-index, and
release records repeat this context. This makes the chain from a successful search to one specific
Lobby's owner, capacity, attributes, and roster reviewable without recording a virtual address.
Releasing a search retires its raw handle but preserves its already-rendered token on a still-live
details binding until `EOS_LobbyDetails_Release`.

Each attribute object keeps the public key and type, sets `value_redacted:true`, and includes
`value_hmac` only when authoritative pairing is configured. The digest is keyed by the capture
identity key and covers the key, type, and canonical value bytes. Equal tokens within one run/key
namespace prove equality of the observed values without disclosing them; tokens from different
namespaces are intentionally incomparable.

`EOS_Platform_Tick` logs its call order and supplies it as `tick_order` to callbacks delivered
synchronously by the genuine SDK during that Tick. The initiating asynchronous API return must
precede that Tick call for a later-Tick proof. A callback delivered on another thread receives
`tick_order:null`; it remains ordered evidence, but is not promoted to later-Tick proof.

Every complete record is written to the open JSONL handle immediately and in order. All ordinary
EOS events—including Tick, Lobby, and Connect traffic—share a bounded hard-flush cadence of at most
one second while events are flowing. Successful or failed genuine-DLL loading, missing original
exports, `EOS_Initialize`, platform release, and SDK shutdown are immediate durability boundaries.
This retains the complete API stream and useful crash evidence without issuing hundreds of
`FlushFileBuffers` calls per second in a busy lobby. The proxy deliberately does not perform file
I/O from `DllMain` under the Windows loader lock; the first resolver/original-load record is its
earliest safe durable lifecycle boundary.

## Build in an isolated staging directory

Requirements are Python 3, CMake, and an MSVC Windows x64 toolchain with `ml64`. Configure directly with the launcher-verified DLL so the generator reproduces its exact exports and ordinals. Configuration and verification read the PE bytes; they do not load or execute the DLL:

```powershell
cmake -S tools/eos_trace_proxy -B build/eos-trace-proxy -A x64 `
  -DEOS_TRACE_ORIGINAL_DLL='C:\verified-staging\EOSSDKOriginal.dll' `
  -DBUILD_TESTING=ON
cmake --build build/eos-trace-proxy --config Release
ctest --test-dir build/eos-trace-proxy -C Release --output-on-failure
```

The post-build parity check is mandatory and fails on a missing/extra export, an ordinal difference, any named export emitted as a native PE forwarder, an unnamed ordinal that does not forward to the renamed genuine module, or a mismatch between the generated coverage manifest and the reference DLL. This image-level check proves export identity and routing; a local code RVA alone cannot prove that arbitrary machine code logs. The generator records the intended `detailed`/`generic_call` mode in `generated/proxy-exports.json`. Runtime smoke coverage uses the inert repository fixture; verification of the launcher DLL remains static and never executes it. The parity report is `build/eos-trace-proxy/generated/export-parity.json`.

The genuine module is intentionally fixed to `EOSSDKOriginal.dll`. It is not a configurable CMake setting, which prevents detailed and generated wrappers from resolving different DLLs. A native PE forwarder encodes the module token `EOSSDKOriginal` (without the extension); the Windows loader supplies the `.dll` suffix.

A build without `EOS_TRACE_ORIGINAL_DLL` is useful only as a compile/export-shape test against the vendored headers. It can have a different export set or ordinals and **must not be deployed into a game**.

The repository's inert fixture exercises both detailed and generic routing without loading the launcher DLL. It validates the proxy mechanics only and says nothing about the game's actual imports, SDK ABI versions, or runtime call sequence.

The same checks can be run explicitly without loading either DLL:

```powershell
python tools/eos_trace_proxy/scripts/verify_exports.py `
  --proxy build/eos-trace-proxy/bin/Release/EOSSDK-Win64-Shipping.dll `
  --original C:\verified-staging\EOSSDKOriginal.dll `
  --headers include/eos `
  --wrapped tools/eos_trace_proxy/wrapped_exports.txt `
  --manifest build/eos-trace-proxy/generated/proxy-exports.json `
  --json-report build/eos-trace-proxy/generated/export-parity.json
```

## Static import inventory (no execution)

Before any authorized run, inventory both normal and delay-loaded imports. This does not execute the game:

```powershell
python tools/eos_trace_proxy/scripts/pe_imports.py `
  'C:\launcher-verified-game\Risk of Rain 2.exe' `
  --dll EOSSDK-Win64-Shipping.dll --json `
  --output build/eos-trace-proxy/ror2-eos-imports.json
```

The inventory reports native PE symbol names and preserves ordinal imports as `name: null`, `ordinal: N`, `native_symbol: "#N"`. With an exact original-derived proxy export inventory, the summarizer maps unambiguous ordinal imports back to names; ambiguous ordinals remain counted as unattributed. Imports obtained dynamically through `GetProcAddress` do not appear in a PE import table. An import is not a runtime observation, so the compatibility manifest stores `imported` and `observed` separately.

## Manual deployment and capture

Only after the authorization boundary above is satisfied:

1. Close the game and launcher process that may hold the DLL open.
2. Record a SHA-256 hash of the genuine DLL.
3. Manually rename the genuine game-directory DLL to `EOSSDKOriginal.dll` in the same directory.
4. Manually copy the parity-verified Release proxy into that directory as `EOSSDK-Win64-Shipping.dll`.
5. Set the three paired-capture variables above in both process environments, using distinct
   `EOS_TRACE_PROXY_INSTANCE_ID` values. Set `EOS_TRACE_PROXY_LOG` to a different absolute writable
   JSONL path for each process. Otherwise each writes `eos-api-trace.<pid>.jsonl` beside itself.
6. Manually start the official launcher, then manually perform only the authorized local Lobby workflow.
7. Exit normally, remove the proxy, restore the original filename, clear the capture key from both
   environments, and use the launcher verification command again.

Detailed and generated call wrappers explicitly load the absolute colocated `EOSSDKOriginal.dll` path and resolve symbols only from that module handle. Any unnamed native PE forwarders name `EOSSDKOriginal` in the export table and are resolved by the Windows loader. If the coverage manifest reports any such forwarders, keep the renamed DLL colocated, use a safe DLL-search configuration, and ensure no conflicting module of that basename is already loaded. Exact export parity cannot eliminate the residual preload/module-search risk for those forwarded calls.

## Produce the compatibility artifact

The checked-in [`docs/compatibility/ror2-eos-api.json`](../../docs/compatibility/ror2-eos-api.json)
is a compact set union of reviewed capture summaries. Summarize each run/key namespace separately;
repeat `--trace` only for distinct processes that belong to that same capture group:

```powershell
python tools/eos_trace_proxy/scripts/summarize_trace.py `
  --template docs/compatibility/ror2-eos-api.json `
  --trace C:\authorized-traces\host.jsonl `
  --imports build/eos-trace-proxy/ror2-eos-imports.json `
  --proxy-exports build/eos-trace-proxy/generated/proxy-exports.json `
  --capture-id authorized-run-01 `
  --workflow-label create-settings-details-leave-exit `
  --launcher-verified-legitimate-install `
  --manual-launch-authorized `
  --game-build-id BUILD_ID `
  --game-executable-sha256 GAME_SHA256 `
  --genuine-dll-sha256 GENUINE_SDK_SHA256 `
  --proxy-dll-sha256 DEPLOYED_PROXY_SHA256 `
  --sdk-version SDK_VERSION `
  --exact-export-parity-verified `
  --require-ready-metadata `
  --compact `
  --output docs/compatibility/evidence/authorized-run-01.json
```

Those provenance arguments are operator assertions from independently recorded evidence; the
summarizer never infers legitimacy, authorization, workflow, or binary identity from a path. It
records SHA-256 and byte/event counts for every input. `--require-ready-metadata` applies the full
run/instance/key/timestamp/event/correlation validation to a single-process capture too. A valid
trace with no records receives capture status `empty`, not `observed`; malformed JSONL fails without
replacing the output. Trace coverage is complete only for an internally consistent,
original-derived inventory with no untraced export.

After review, set-union independent summaries with the separate merger. The import census it reads
is made from the same installation:

```powershell
python tools/inspect_game.py 'C:\launcher-verified-game' `
  --our-library build/Release/EOSSDK-Win64-Shipping.dll `
  --reference-sdk C:\verified-staging\EOSSDKOriginal.dll `
  --out build/eos-trace-proxy/inspection.json `
  --portable-census-out build/eos-trace-proxy/ror2-eos-import-census.json

python tools/eos_trace_proxy/scripts/merge_capture_summaries.py `
  --template docs/compatibility/ror2-eos-api.json `
  --capture-summary docs/compatibility/evidence/authorized-run-01.json `
  --capture-summary docs/compatibility/evidence/authorized-run-02.json `
  --import-census build/eos-trace-proxy/ror2-eos-import-census.json `
  --output docs/compatibility/ror2-eos-api.json
```

The merger unions API/version/result/direction facts and retains `observed_in` plus per-capture
counts. It emits no global event timeline, never intersects pseudonyms from different run/key
namespaces, and keeps pairing, callback-deferral, closure, safe scalar, source-summary, and raw-trace
hash evidence scoped to each capture. A successful SDK search enumeration is not promoted to a
claim that the game browser displayed a Lobby or that it was joinable.

For two or more `--trace` inputs, every non-empty trace must have the same valid `run_id` and
`identity_namespace`, one distinct `instance_id`, a positive UTC timestamp, and internally
consistent event/correlation IDs. A mismatch fails without replacing the output. The generated
`event_sequence` is a deterministic privacy-safe merge by `time_us`, `instance_id`, and local
`order`. It retains only run-scoped PUID/lobby pseudonyms from an allowlist; raw or malformed
identity fields make paired summarization fail. Cross-machine wall-clock skew means this merge is a
display order, not proof of cross-process causality.

`paired_trace_evidence.async_callback_deferral` correlates each completion with the initiating call
and the new asynchronous API-return boundary record. `authoritative_pairing_ready` becomes true only
when the pair metadata is complete, every observed callback follows its API return on that
instance's order, both traces share at least one PUID pseudonym and one lobby pseudonym, and no
required pseudonym was unavailable. A return with no callback is reported separately because a
capture may legitimately stop with an operation pending.

## Implementation and lifetime guarantees

One-shot completion contexts are stored in a mutex-protected shared-ownership registry and addressed through monotonically unique opaque tokens that are never reused. A callback atomically claims its context before restoring the application's original `ClientData`, so duplicate or stale callbacks cannot bind to a newer context. Notification contexts remain registry-owned until the corresponding EOS remove call returns; an in-flight callback holds shared ownership while the application callback runs. Lobby and search ownership is associated with its platform, so `EOS_Platform_Release` retires only that platform's remaining contexts; successful `EOS_Shutdown` clears all registries. Calls made reentrantly from application callbacks continue into the genuine SDK.

Every asynchronous detailed wrapper logs the call, invokes the genuine void-returning API, and logs
`direction:"return"` only after that invocation returns. The wrapped completion logs
`direction:"callback"` before entering the application's callback. A conforming capture therefore
has `call.order < return.order < callback.order` under one correlation; an inline callback is
preserved as contrary evidence instead of being hidden.

For stronger callback evidence, also require a non-null callback `tick_order` whose corresponding
`EOS_Platform_Tick` call follows the asynchronous API's return. Plain
`call.order < return.order < callback.order` proves deferral past the API return, not by itself that
the game advanced a later Tick.

Each completed JSONL append is serialized and flushed. The per-process `order` field defines
cross-thread order within one instance; `event_id` makes those local orders globally unique within a
configured run. A crash can still lose an event that obtained an order number but had not completed
its append, so gaps are possible. Logging adds latency and should be used only for short diagnostics.

## Limitations

- Header layouts must match the genuine SDK ABI used by the game. Exact export parity does not prove struct-version compatibility.
- Every named export is call-traced, but only Lobby/platform lifecycle wrappers decode structured fields or callbacks. Legacy names and fields without a layout known to the vendored headers are deliberately left argument-opaque.
- Unnamed ordinal exports cannot be attributed through an ABI name. They remain native PE forwarders and force `instrumentation_complete_for_inventory` to false; named original-only exports use privacy-safe generic call tracing and do not create this gap.
- Paired PUID correlation depends on the genuine SDK successfully serializing each valid handle.
  Failure is logged only as `puid#unavailable` and prevents an authoritative-ready summary; the raw
  handle or PUID is never used as a cross-process identity.
- Search/details handle tokens correlate records only within one process. Cross-process Lobby and
  roster correlation uses the run-keyed Lobby/PUID tokens, never equality of opaque handles.
- Attribute HMACs prove equality only inside one run/key namespace. They do not reveal a value or
  establish that a particular game UI displayed it.
- Without all three paired-capture environment settings, pseudonyms intentionally remain
  process-scoped and multiple traces cannot be summarized as authoritative paired evidence.
- UTC timestamps deterministically merge logs but do not remove cross-machine clock skew. Use local
  order/correlation IDs for call-return-callback proofs and independently synchronized clocks for
  claims about cross-machine causality.
- Valid EOS input pointers are assumed; the proxy cannot safely recover from an application passing invalid memory.
- The genuine SDK owns callback scheduling. The proxy preserves it and does not create worker threads.
- Handle-release order and a bounded clean run can reveal errors, but cannot by themselves prove the
  mathematical absence of use-after-free or unbounded memory growth. Such claims require separate
  sanitizer/verifier or bounded resource-sampling evidence and must retain that limitation.
- A process terminated before removing notification registrations or calling `EOS_Shutdown` may leave registry allocations until the operating system reclaims the process.
- This tool does not establish that a copy is genuine, that a launch is authorized, or that the trace represents gameplay. Those are external evidence requirements.
- Do not use the proxy for public matchmaking, gameplay transport, anti-cheat testing, or any attempt to bypass platform controls.
