# NativeScene acquisition authority — Worker A checkpoint

This is a foundation checkpoint, not a completed migration. Do not interpret the
new acquisition counters as coverage of all existing engine interactions.

## Public contract for B/C

- NativeScene owns the coordinator and exposes request/status access; consumers
  never receive draw execution authority. A dependency key is scope + stable
  source identity + source revision + dependency kind + property identifier.
  The source owner must supply lifetime-safe IDs and revision events. Raw engine
  pointers and raster ordinals are insufficient.
- Submit returns a unique ticket and an admission bit. Only the admitted
  request schedules work; duplicates merge consumer bits, priority and
  requirements. Each dependency stays separate. Keep the ticket, and deliver
  completion via the producer's event; do not poll or submit per frame.
- The coordinator owns state transitions. Complete publishes a permission
  generation after a producer has published immutable results. Partial and
  unsupported results cannot automatically resubmit. Explicit retries are
  capped at two and get a new ticket serial. Invalidate on source revision
  changes and remove the old key; stale completions cannot publish. Scope and
  runtime resets drop all tickets. Resource residency events must be delivered
  by the residency owner. No engine objects in the coordinator.
- Worker B supplies stable identities, per-property revision sources and
  immutable prepared material/placement data. Worker C supplies bounded queue
  scheduling and event delivery. Coordinator locking only protects metadata;
  no preparation, engine callback, GPU wait or submission is performed under it.
- The table is capped at 8192 entries per session/scope; consumers must retire
  obsolete keys on revision changes. Capacity failure is explicit, not a draw
  permission. No per-frame table traversal.
- Try prepared data, shared caches, safe engine metadata, natural observation,
  then additional draws. The owner must exhaust earlier routes. ClaimNaturalDraw
  disarms the ticket once. Only verified engine hooks may call engine operations.
- Additional draw policy defaults to zero during gameplay and loading.
  A future NativeScene executor may configure a scope once and claim a one-shot
  reservation at a verified safe boundary. Per-frame, per-scope and outstanding
  limits are enforced independently. No executor is installed here and grants
  are not counted as executed draws.

## Source audit at f5a3c065

| Call site | Frequency / ownership | Action |
| --- | --- | --- |
| DX12NativeScene::OnRenderPassBegin / ObserveFullNativeRasterDraw | Existing original render pass, render-thread state | Preserve ABI identities; material acquisition currently called per eligible pass. |
| ObserveRasterMaterial | Eligible geometry; cache after extraction | Shares positive or negative scene ancestry result within one observation; cross-frame migration still requires stable revision producers. |
| ObserveSCMRigidCaster / RuntimeGeometryCapture::Observe | SCM and original draw; CPU pointers copied before async decode | Existing bounded capture and stability sampling; retain intentional multi-frame stability checks. Ancestry and candidate construction still precede dedup. |
| ObserveFullNativeRasterDraw rigid mover path | Original draw; prepared exact-source cache bypasses known static owner lookup | Preserve; migrate remaining ancestry through lifetime-safe placement identities. |
| BeginFullNativeRasterInputs | Once at opaque boundary; immediate context | Existing OM/PS/IA state seed; retain. |
| ObserveNativeInputSourceViews / StampFullNativeIndexedDraw | Bind detours and original draw; render-thread state | Preserve actual shader permutation, SRVs, depth-tested identities, resource revisions; not blanket acquisition. |
| CaptureProjectedConstants / CaptureRasterProjectedDraw | Eligible projected draws; immediate context | Live constant-buffer version and draw-local binding evidence; no speculative cross-frame cache. |
| CaptureRasterTerrainDraw / CaptureRasterPbrGrass | Eligible terrain/grass draws; immediate context | Live GPU snapshots; separate persistent authored metadata from per-draw constants before migration. |
| FinishFullNativeRasterDraws / NativePBR::FrameProducer::PublishProjection | End of raster pass; immutable publication and texture transfer | Audit transfer/residency internals and wire revision completion events next. |
| NativePBR::FrameProducer::Dispatch | Consumes raw raster, scene and projection publication | No direct geometry replay in this function; material/texture preparation internals remain to audit. |
| NativePBR::CaptureTextureSetSnapshot | Engine-side TXST acquisition; checks live paths and metadata revision | Existing partial cache; preserve exact-path validation until mutation hooks prove revision coverage. |

This is a source inspection, not a proof of all engine-thread ownership or
absence of explicit rendering elsewhere. Additional draw execution has not
been enabled or migrated. No new visibility or material authority gates,
raster ABI modifications, snow ABI work, or FG changes.

## Validation

Catch2 policy tests cover duplicate pending requests across 600 synthetic frames,
single natural observation claim, partial result, bounded retry, stale tickets,
scope reset, default-zero authorization, loading-only opt-in, frame/scope and
outstanding draw limits. These are source-level tests; they require CI or a local
build to execute. Runtime Tracy evidence, original/extra draw counts, pending
age, producer notifications, actual consumer migration, scheduler wiring,
thread audit and cross-frame acquisition suppression are outstanding.

## A01–A09 lifecycle checkpoint

The coordinator now offers a transaction-owned immutable publication slot.
Publish validates the active ticket and cumulative acquired/unsupported masks
under the same lock as installation and completion. The producer must not
independently install an authoritative payload; Worker B must integrate the
slot and source-owner invalidation events. The API cannot prove semantic validity
of type-erased payloads or revoke a copy already retained by a consumer.
Consumer authority must revalidate identity/revision at consumption boundaries.

Subscriptions are distinct from attempt serials. Latest permission events
coalesce per subscription and are drained in bounded batches by consumer bit.
Cancellation and invalidation survive reset until drained. Admission generation
allows blocked callers to defer retry until capacity changes. Terminal retirement
requires delivered events plus source-owner confirmation of durable positive or
negative cache ownership (except cancellation). There is not yet an integrated
durable negative-result cache or Worker C scheduler wake/drain consumer.

Requested/acquired/unsupported masks are separate; partial completion cannot
mark unresolved properties ready. A newly merged requirement is visible to the
producer through Read. Cumulative payloads preserve previously acquired bits.
An indexed natural-draw claim has an atomic negative fast path and locked exact
claim on possible matches. No production hook uses it yet because source IDs and
revision coverage from Worker B are not present. Route exhaustion is recorded
in order by the producer, not inferred from mere pending state. Cancellation
and invalidation release outstanding draw reservations. No draw executor exists;
both production budgets remain zero. A future executor still needs RAII and
quiescence semantics; policy-only test authorization is not execution.

Executable change: the existing original geometry callback now shares one
stack-only owner observation between mover detection and raster metadata,
including negative results. Added actual opaque draw-hook and material/ancestry
counts. No cross-frame cache based on engine pointers is introduced.
Geometry revision is insufficient to certify raster material source freshness;
TXST provenance revision does not cover all live property mutations.
ObserveRasterMaterial still executes before the old snapshot cache comparison.

Explicit-call source inspection: DX12Resources.cpp, DX12NativeCharacterCasters.h,
DX12NativeScreenProbe.h, DX12ProjectedInputs.h, DX12NativeEnvironment.cpp,
NativeCubemaps.cpp, Hooks.cpp and State.cpp were inspected for direct render/draw
and replay calls. No engine geometry replay was found in the listed native
capture/transfer/scene files; NativeCubemaps invokes a native water SSR Draw.
This limited search does not certify all transitive engine calls or detours.
Original draw count is scoped to StampFullNativeIndexedDraw, not global Skyrim.
No ABI, gates, FG or snow changes. New tests added, execution pending.

Follow-up: the coordinator is scope-bound in NativeScene, and the RAII draw
reservation helper releases outstanding capacity and emits cancellation when
abandoned. Existing nonzero authorizations are policy-test-only. Mixed
positive/negative outcomes remain Updated rather than certifying all properties
Ready; terminal retirement is allowed after all bits are resolved and delivery
is complete. Contended lock acquisition counts and cumulative wait nanoseconds
are reported. The live raster material path also reuses pure ice classification
(including negative results) keyed by the exact TXST editor ID and retained,
immutable catalog snapshot. This does not prove freshness of mutable engine
properties, and does not bypass the rest of ObserveRasterMaterial. Cache limit:
1024 exact IDs; a miss at capacity performs the existing pure lookup without
retaining a new entry. This is distinct from the 8192-entry coordinator limit.

Retirement follow-up: resolved entries now move into a distinct bounded
revision-keyed retained-result store (8192 entries), including unsupported
property masks. Repeated equivalent submissions return the retained result
without a new attempt. A newly requested property reopens the same
subscription while preserving previously classified properties. Retained
results are not automatically evicted under capacity pressure. The source
owner must invalidate the exact dependency key on a revision change;
InvalidateSource is independent of attempt serial replacement. Scope reset
invalidates and notifies both temporary and retained subscriptions. A
natural-draw claim cannot rearm the same route within the same attempt.
No producer or runtime scheduler has yet been migrated to these APIs.

## Production integration checkpoint (ordinary static Lighting)

At starting HEAD 6cf3188, no newer Worker B/C acquisition interface was
present. Existing ScenePrepWorker captures PreparedMaterialSource for
attached geometry, then publishes Shape::identity and Grid::geometryRevision;
those certify the immutable scene snapshot, not current authored raster
material mutations. Existing NativeScreenProbe::QueueRasterPreparation uses
RuntimeTaskGate::TrySubmit(Material), consumes immutable raw-input snapshots,
and matches resident rows by snapshot identity or exact value equality.
It still checks finished jobs and texture retry cadence from Dispatch.
No authoritative property-specific source revision, source lifecycle
validation or scheduler completion-event subscription is available.

The existing renderer now performs an early ordinary-material cache lookup
in ObserveFullNativeRasterDraw, before ObserveRasterMaterial, for exact
prepared static caster candidates. TryReuseOrdinaryRasterMaterial uses the
existing material cache and returns its immutable snapshot only when the
live witness matches: ordinary default Lighting, no alpha/skin/dynamic/
projected/grass/discovery, opaque alpha, exact authored and observed flags,
NIF parameters, clamp, UV transform, vertex color participation, retained
texture-set snapshot and immutable catalog identity. The slow route records
eligibility only after verifying non-ice classification. Pointer values
are candidate selectors, never sufficient evidence of material equality.
On mismatch the original observation runs; live checks can be duplicated
on a failed fast-path attempt. No specialized material or raster ABI changed.
The same immutable raster source continues into NativePBR's existing bounded
material preparation route. No extra acquisition draw or new scheduler exists.

This reduces full observation and snapshot reconstruction on cache hits,
but still performs required live authored/NIF and TXST validation every
eligible draw: the missing mutation contract prohibits skipping them.
The 600-frame fixture tests the production value predicate, not engine
execution, scheduling or the full ticket lifecycle. Counters distinguish
ordinary cache candidates/hits/misses and live witness executions from the
full observation count. Worker B must provide authoritative lifetime/revision
evidence before replacing this witness with a cheap revision check; Worker C
must provide completion/residency/capacity events. Do not use geometry revision
as a substitute, or install a parallel identity or task dispatcher.

## Convergence checkpoint after 55bf0ce

The branch still had no Worker B/C convergence commits at inspection.
No new coordinator, persistent cache, identity, source revision, or scheduler
was introduced. Ordinary static material reuse now runs independently of the
character-caster branch and acceleration correspondence. If static caster
evidence is already available it only avoids a live owner lookup; otherwise
the original draw must establish a static, non-actor, non-dynamic owner
using the existing stack-only owner observation. Without that evidence the
existing observation route remains authoritative. This is intentionally not
a claim of lifetime-safe static source identity: the exact live material and
texture witness remains mandatory.

A rejected candidate passes its already captured metadata and immutable
texture snapshot directly to ObserveRasterMaterial in the same original
draw callback. No witness persists across a draw boundary. The original
classification, placement and visibility checks still run. Early rejections
before witness capture use the normal observation. Instrumentation now counts
authored flag calls, NIF parameter calls, texture snapshot calls (each non-null
call includes eight live path reads, and some misses do additional signature
reads), UV reads, grass source reads, independent cache hits and rejected
witness transfers. OrdinaryCandidate, OrdinaryLiveWitness and
OrdinaryCandidateMiss Tracy zones distinguish lookup and miss costs.
The 600-frame fixture models the shared value transfer helper, not a real
engine draw, scheduler integration or elimination of steady-state acquisition.

Remaining contracts: Worker B must supply source-owned lifetime tokens
with destruction/reuse invalidation, independent authored material and TXST
content revisions, current scope/session validation and revision-bound prepared
material lookup/publication independent of acceleration. Worker C must
expose bounded admission/backpressure events, completion and residency
events and permission delivery independent of saturated preparation queues.
NativeScreenProbe still uses its existing finished-job check and frame-based
texture retry cadence. Do not wire tickets to opaque pointers or geometry
revisions, or claim targeted natural observation has been integrated without
these source contracts. The coordinator remains unchanged.

## Worker B — converted TXST provenance checkpoint

The existing conversion provenance owner retains a bounded ref-counted
BSShaderTextureSet reference per entry. An address cannot be recycled while
its provenance owns the object. Monotonic conversion identities and per-entry
provenance revisions are published in TextureSetSnapshot only for exact,
unambiguous converted TXST evidence. Direct forms and unresolved provenance
remain zero-stamped. The global metadata epoch still guards cache reuse;
these stamps do not certify mutable texture paths, content, or material state.
The existing 32768-entry capacity behavior remains, with retired owners
released outside the mutex. Retention extends converted texture-set lifetime
until eviction; memory and engine shutdown behavior require runtime validation.
No geometry or material object is pinned by this change.

CaptureTextureSetSnapshot derives conversion signatures from the eight paths
already observed instead of repeating eight engine path reads on misses.
Conservative live validation remains. No ordinary material witness is removed
and no acquisition ticket is certified by this stamp. Geometry/placement
lifecycle, authoritative material mutation coverage, source invalidation,
Worker C event integration and production 600-frame validation remain open.
