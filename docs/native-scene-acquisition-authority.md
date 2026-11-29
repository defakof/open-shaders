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
