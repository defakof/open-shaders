# Permanent geometry-owned snow placement — required architecture

Snow placement is geometry data, not frame data. Once acquired, it must be baked into the authoritative native geometry representation. NativePBR owns appearance only. This is a mandatory acceptance criterion, not an optional optimization.

## Required invariants

- Acquire authored placement once and resolve coverage into immutable geometry-local data, including stable primitive/surface identity and coverage. Do not retain a frame-dependent projection as the final coverage representation.
- Primary raster visibility and secondary DXR hits resolve the same baked coverage from native geometry; raster is allowed for initial discovery only, not subsequent placement decisions.
- Quality, temporal resets, camera movement, occlusion, descriptor paging and BLAS/TLAS rebuilds cannot remove or change placed snow. Preserve across streaming by stable asset/placement identity; release physical GPU allocations only with correct lifetime, and restore from authoritative baked data, not fresh raster observation.
- New acquisition budgets may throttle new work only. Existing placement cannot be dropped by fixed per-frame row, texture or descriptor quotas. Use a persistent addressable coverage representation; no arbitrary placement cap.
- Cover ordinary projected, base-object, landscape, special/LOD and moving/skinned placements with appropriate local/rest coordinates. Preserve existing authored coverage, not legacy appearance.
- No DX11 appearance or coverage fallback after acquisition. Keep DX12-off behavior unchanged.
- Native Cooker should eventually provide the same geometry-bound coverage contract for offline-prepared assets.

## This checkpoint

The existing stationary ordinary projector publication is now write-once. A refreshed material snapshot or appearance policy no longer replaces an already acquired publication in the stationary route. Secondary publication can rebind a uniquely known stationary projector to exact geometry in the current acceleration scene without a current projected raster draw. New transfers cannot overwrite that resident secondary row.

This is an incremental ownership correction, NOT completion of coverage baking. The retained mask/constants still evaluate authored coverage at shading time, primary still consumes raster direction, scene lookup still uses per-frame projection rows with fixed record and descriptor capacities, and other placement classes and unloaded/recreated geometry are not migrated. Multiple projectors per instance require a representation that can encode them without arbitrary selection. Do not mark the requirement complete until those dependencies are removed. Compilation and in-game validation are pending.


## Geometry-local bake implementation

Ordinary stationary projected snow now has a two-stage native acquisition. The first compute stage measures each triangle's authored projected mask and base-normal texture texel density. The second resolves coverage once in a triangular barycentric lattice, quantizes it to UNORM8, and compacts uniform triangles to a single coverage value. Readback is asynchronous and only for the new geometry field. The independent scope/placed-shape store retains immutable data across scene resets and geometry recreation, with a content signature over positions, indices and authored vertex attributes. Acceleration shading data embeds the compact field using the formerly reserved geometry binding word. Prepared primary visibility and secondary hits sample the same field; the original projector is no longer acquired for matched instances with resident baked coverage. Existing fields never consume the projection-row/texture quota.

This is an actual bake for the admitted stationary ordinary projector class, not a claim of full scene placement coverage. The representation is a source-texel-density UNORM8 approximation, and oversized new acquisitions are deferred rather than silently downsampled. Terrain, special/LOD, moving/skinned, raster-only geometry and multiple projectors per placed shape still need their own acquisition and mapping; persistent disk/cooker serialization and native geometry residency under pressure remain outstanding. Build and runtime verification remain required.

New nonuniform coverage sampling runs in 4,096-word asynchronous batches with round-robin source admission. This bounds new GPU work, not the resident coverage count. Completed triangle fields are compacted incrementally; only a complete successful field is published.
