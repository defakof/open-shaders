# Worker 05-S/I executable checkpoint

Source-level implementation, not a validated runtime release. Starting commit b6e6e47cad4b1636c30768081cdb4e165808954e.

## Coverage and classification
The ordinary projected Lighting route (techniques None, Envmap, Glowmap, non-skinned)
requires both ProjectedUV and Snow descriptor bits, plus the original projection
row, direction, mapped base normal, vertex alpha and authored mask. Coverage is
the original hard threshold or soft transition. The procedural route bypasses
the three projected appearance texture samples but retains the coverage mask.
Other projector techniques preserve their original path. BaseObjectIsSnow is
not automatically full coverage: Lighting.hlsl GetSnowParameterY uses it with
alpha. Terrain PackedSnow remains an appearance modifier. The existing CPU row
mask originates from BSLightingShaderMaterialLandscape::textureIsSnow and
path-verified borrowed NativeLayerSources. Ordinary MTLand now evaluates
classified snow layers procedurally at their original blend weights, retaining
available original alpha masks for the legacy normal overlay on uncovered
terrain. Missing non-snow layers still reject rather than renormalizing.
Known resident displacement is preserved, but unavailable snow-layer
displacement cannot be certified; LOD transition remains unchanged.

The native-only exact TXST editor-ID catalog (Data/NativePBRIceMaterials)
accepts one JSON file named <TXSTEditorID>.json with e.g.
`{"profile":"glacial"}`. Allowed values: non-ice, clear, glacial, frosted,
fractured. Unknown or conflicting entries resolve to 0. Explicit profile
metadata is separate from shared TruePBR recipes and cannot convert a vanilla
material to TruePBR. No automatic filename or multilayer inference and no
shipped asset mappings; only explicitly configured recipes activate ice.
Reserved controls.y bits 24..26 carry the classification; binary layout and
all raster and specialized ABI strides are unchanged. This is a semantic
extension to previously unused material-record bits; rebuild CPU and shaders.
The existing catalog path may not resolve every legacy asset. No claim of
stock glacier coverage.

## Evaluation
NativeMaterialSurface now invokes snow and ice evaluators and publishes actual
base, normal, roughness, F0, metallic and emission/AO values. Direct and indirect
BRDFs already consume F0.rgb, roughness and metallic. No custom granular
scattering lobe is claimed. Ice uses an opaque, bounded approximate diffuse
return with artistic Beer-Lambert absorption, no transmitted scene radiance.
Four ice profiles share quintic gradient noise, precision and footprint helpers.
Fractures use filtered zero-contour noise, not a geometric crack or Voronoi.
Sky/IBL/direct consumers use existing BRDFs. Snow over ice uses one-record
parameter blending: exact endpoints, approximate fractional response.
Full opaque replacement suppresses underlying specialized lobes; partial snow
scales supported coat/fuzz/SSS weights and leaves unsupported specialized
properties unavailable rather than claiming exact mixture. Legacy coat is
already attenuated by the existing projection branch. An exact mixture needs
another independently represented surface and coverage; no layout extension
is approved. For example, another 32-byte base record plus 2-byte coverage
would cost at least 34 bytes per affected pixel before alignment/directory.

Primary and static secondary shared evaluator paths are wired; secondary
coverage depends on actual projection row and descriptor publication. Static
world coordinates are used; moving rigid coordinate equivalence and posed
materials are not certified. Missing footprints produce reduced detail.
The NATIVE_PROCEDURAL_SNOW and NATIVE_PROCEDURAL_ICE compile-time comparison
switches default on; runtime developer UI controls are outstanding.
The projected source still requires underlying base textures before coverage;
ordinary classified terrain snow bypasses missing appearance bindings at
evaluation time. No native texture retirement or measured VRAM saving is
claimed. No changes to authored opacity or geometry, raster ABI,
specialized ABI, D01/D02/D11a, or lighting ownership.

## Validation and limitations
CMake native shader validation now compiles both standalone fixtures.
Neither compiled nor dispatched locally. Build/CI and in-game validation
pending. Source audit identified appearance residency coupling and stochastic
sampling as potential instability causes, not confirmed runtime causes.
Ordinary terrain snow no longer requires a valid appearance-only binding for
classified snow layers. Borrowed seam coverage still requires exact-path
producer metadata, and runtime parity remains untested. Non-snow layer
rejection, base-object snow, LOD, tree projection, transparent and multilayer
ice need further work. No measured performance or VRAM
claims. The native path remains feature-limited where prior unsupported
techniques/properties exist. This is a partial executable integration.
