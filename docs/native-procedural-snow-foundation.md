# NativePBR procedural snow — Worker 05-S foundation

Status: source-only partial checkpoint. The production path is not switched on.
Starting commit: aed6cd441e8179df5c786a027de1364c5d5fdcfd. Existing runtime behavior and all ABIs are unchanged.

## Audit

- NativeProjection.hlsli computes the projected mask from the authored noise
  texture, mapped normal, direction, vertex alpha and projector parameters.
  The soft transition uses smoothstep(0,1,5*(0.1+coverage)); the tint-only branch
  uses a hard positive threshold. Do not replace either with a new slope mask.
  The appearance texture checks can reject otherwise computable soft coverage.
  The stochastic triplanar appearance samples are another possible instability
  source, not a demonstrated root cause. Preserve the authored mask texture.
- NativeMaterialSurface.hlsli requires resident base color and normal
  descriptors before projection. A valid fully snow-covered receiver may
  consequently be rejected before its snow appearance is evaluated. Do not
  bypass those checks unless coverage can be established independently;
  mapped base normals are currently part of the coverage expression.
- NativePBRProbe.hlsl6 rejects an entire landscape sample when a contributing
  layer has an invalid binding, missing material, or failed evaluation.
  PackedSnow currently changes color and roughness. Lighting.hlsl treats
  PackedSnow as an appearance modifier, not an authoritative snow-layer
  coverage fraction. Do not reinterpret it as one.
- LandscapeTexture5to6IsSnow.z is a snow-mask enable parameter in the
  legacy shader, not a snow fraction. The producer semantics of the row
  snowMask and borrowed layer classification must be verified separately.
- Lighting.hlsl adds special LODOBJECTSHD and tree projection behavior not
  reproduced by the simple NativeProjection formula. Snow permutation flags
  alone do not establish per-pixel coverage or prove that a projector is snow.
- NativeMaterialSurface currently invalidates specialized presence on
  projection instead of retaining the uncovered fraction. Specialized v2
  does not by itself provide a verified independent two-material BRDF mixture.

## Implemented foundation

NativeSnowMaterial.hlsli implements resource-free continuous 3D quintic
value noise, analytical gradients, surface-gradient normals, smooth footprint
attenuation, a conservative roughness approximation, and ice dielectric F0.
It consumes a separately validated coverage scalar, and never changes that
scalar. Missing footprint suppresses procedural variation. No frame, screen,
or draw-ordinal seed is used. No new GPU resource or ABI field is introduced.
Frequencies and tuning constants are provisional. Stable material-space
coordinates and a matching conservative footprint remain caller obligations.
The response mixer is intended for independently evaluated base and snow
lighting; it does not imply the current runtime publishes both.

NativeSnowMaterialValidation.hlsl is a standalone fixture for deterministic
evaluation, gradients, finite/hemisphere normals, filtering, Fresnel, coverage
preservation and response endpoints. Compile with the NativeComposite include
directory and dispatch once, then read the failure bitmask from u0. It has not
been compiled or dispatched and is not yet registered in CI.

## Remaining integration (not certified)

1. Verify authoritative snow-only projector identification and mask parity,
   including hard tint, LOD, base objects, terrain classification and seams.
   Separate coverage availability from appearance residency; retain necessary
   base normal and authored mask inputs.
2. Establish stable world/object-local coordinates and conservative primary
   and secondary footprints; validate moving receivers and large-world cells.
3. Wire the shared evaluator into raster-local and secondary material
   evaluation. Add the development toggle before switching runtime appearance.
4. Integrate energy-consistent dielectric direct and indirect BRDF responses.
   Establish fractional specialized-lobe and emission weighting. Do not
   silently extend ABI v6 or Specialized v2; report any needed contract change.
5. Audit residency by role and remove only exclusive snow appearance resources
   after all native consumers have migrated. Measure actual DX12 and total VRAM.
6. Diagnose black terrain and projection flicker with runtime material/coverage
   evidence. Test with temporal reconstruction disabled, FG on/off, and compare
   DX12-off against dev. Build C++, compile DXIL, lint shaders, and profile.

No runtime fixes, performance gains, VRAM savings or coverage parity are
claimed at this checkpoint. D11a, D01/D02, ownership gates, protected baseline,
and existing lighting paths are unchanged.
