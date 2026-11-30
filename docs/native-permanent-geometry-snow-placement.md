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
