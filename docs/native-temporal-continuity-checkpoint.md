# Native temporal continuity — source checkpoint

Starting HEAD: a89098f4ab10a0ff4214e7de7a60005179ae8ff3

## Executable changes

- Keep loading-screen reset, dimensions, scope, consecutive frame, motion/jitter, diagnostic and quality compatibility checks. A submitted producer need not already be completed; the existing GPU queue fence wait establishes execution order.
- Use existing per-receiver direct visibility evidence for positive local rejection only, with both sample coordinates checked against their respective sparse trace pattern.
- Treat environment and static geometry publication changes as local signal revalidation, rather than rejecting all indirect history. Existing material, receiver and contribution validity remain required. Changed publications require fresh radiance agreement even when neighborhood clipping is enabled.
- Use the existing descriptor table for the two visibility SRVs; root parameter DWORD count and raster/material ABI are unchanged.
- Skip history remap uploads when history is rejected or disabled; fast-path identical immutable geometry order on material-only publication. Add remap Tracy zones and gate diagnostics.
- Publish exact static draw-range identities under the existing geometry owner, invalidated on topology change or owner retirement. Remove cross-frame draw-range hashing from reconstruction.

## Boundaries

Aggregate direct visibility bits cannot certify every light path or identify a specific changed occluder. Full sparse spatial/per-light visibility dependency tracking remains outstanding. Unsampled pixels rely on current spatial radiance evidence, not stale visibility bytes. Do not claim that all occluder changes or indirect secondary-hit changes are handled.

Draw-range matching now consumes exact, persistent geometry-owned range IDs. The producer interns ranges under the live topology; reconstruction only copies the immutable IDs into its existing table. IDs are not recycled. Moving/skinned receiver history still requires further producer work. Multi-frame recovery is not enabled because current motion is only a one-frame reprojection. Quality changes remain incompatible; Raw must never accumulate. Native FSR reset policy is deferred to its approved design checkpoint.

## Windows validation

Build all C++ and HLSL variants. Test Raw, Quality, Medium and Performance, with FG on/off. Compare stationary jitter, moving camera, streaming subcell crossings, material-only republication, environment capture updates, new/removed/moving occluders and loading-screen transitions. Check NativeTemporal diagnostics, Tracy remap zones, GPU validation and ghosting at checkerboard boundaries. No compile or runtime result is claimed by this checkpoint.
