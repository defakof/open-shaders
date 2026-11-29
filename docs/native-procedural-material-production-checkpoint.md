# NativePBR production continuation — bounded retirement checkpoint

Base: 09268c376e68c225c72c5496ab728c71eef3eb4e. Source-only checkpoint; build and runtime verification remain required.

## Ordinary projected snow

The existing projector capture only admits Lighting technique None. The
experimental developer combo selects original native texture appearance,
procedural with retained textures (previous behavior, default), or procedural
with the three appearance SRVs omitted. Each published projection row encodes
its own decision in previously unused sampler word bits 30–31. Both primary
and static secondary consumers read that decision; old rows remain immutable.
No D01/D02/D11a changes. Coverage mask role 3 and constants are never retired.
Shared resources can still be imported for other rows; unrequested cache
entries age out through the existing 120-frame cache policy, with in-flight
resource ownership retained. Role counts are references, not unique allocations.
No claim that fully covered projected snow no longer needs the underlying base
texture set: mapped normal and base descriptor requirements remain.

## Opt-in opaque legacy ice preparation and retirement

In Data/NativePBRIceMaterials/<verified TXST editor ID>.json, use e.g.
`{"profile":"glacial","retireOpaqueAppearance":true}`.
The optional flag defaults false and is read in the immutable session catalog.
The mapping must be verified by the author. Conflicting profile OR retirement
decisions become unknown. Restart to change catalog policy.

Only ordinary/default or legacy multilayer raster Lighting shapes with captured
non-skinned, non-dynamic, no-alpha-property evidence, material alpha 1,
no projection, explicit parallax, model-space normal, character, glow or
other rejected flags qualify. Existing refraction and unsupported material
rejections remain. Other multilayer materials retain their existing path.
The original engine draw/geometry/coverage remains untouched. Native appearance
retirement is raster-only: scene and alpha-ray recipes are not certified or
retired by this flag. All original DX11 resources remain engine-owned.

Previously reserved controls.y bit 27 marks this immutable recipe. Bits 24–26
still encode profile. No ABI stride/layout change. CompileRecipe and GPU
admission skip appearance requirements for the supported recipe while retaining
authored paths for diagnostics. NativeMaterialSurface evaluates the procedural
profile before checking or sampling any texture descriptor. Valid source
identity/revision and certified raster inputs are still required. A mismatch
is a localized invalid receiver, never an attempt to sample retired textures.
No CPU preparation/import request or descriptor admission is made for those
appearance roles. Shared seed resources and other consumers can retain copies.

Missing persistent object-local coordinates means the early route evaluates
the stable profile with zero footprint (uniform appearance, not world-space
swimming). Fine fractures/striations are intentionally unavailable there.
Other procedural routes retain their prior coordinate limitations. This is not
full primary/secondary parity; a future acquisition contract is needed.

## Diagnostics and verification

NativePBR diagnostics now include projectionRetiredAppearanceRoleReferences,
projectionCurrentSlotBytes, rasterOpaqueIceRecipes,
rasterOpaqueIceOmittedRoleReferences, and
rasterMaterialTextureBytesIncludingSceneSeed. These are measured fields when
executed, not savings claims. Compare identical captured scenes with the
projected combo retaining vs retiring; wait for normal cache retirement and
GPU fences before comparing memory. For ice compare the same verified mapping
with retireOpaqueAppearance false/true after restart. Inspect D14 material
validity, base color, normal, roughness, direct and indirect diffuse with
temporal reconstruction off. Do not enable D11a. Capture NativePBR GPU ms,
projection cache and slot bytes, native material texture bytes and total DXGI
memory, FG on/off and DX12-off baseline. Run CMake native_shader_validation
and the actual production C++/DXIL build; fixture execution still outstanding.

No shipped stock IDs: the public DynDOLOD log
https://stepmodifications.org/forum/topic/19903-dyndolod-300-alpha-221/page/91/
reports LandscapeFrozenMarshIce01 [TXST:0007506D] in Skyrim.esm. It is a
candidate for direct master/NIF inspection, not proof of the current
load-order texture paths, opacity or appropriate ice profile. This environment
does not contain the masters or BSA/NIF assets. Do not turn names alone into
automatic replacement rules.

## ABI proposal — approval required, not implemented

Retain the existing base record as underlying material. A separate compact
sparse snow directory can use one uint per affected-grid pixel (zero = absent,
otherwise index + 1); a packed 16-byte snow record can hold coverage,
octahedral normal, half RGB reflectance, roughness and F0/profile flags.
Coverage must stay separate from specialized validity and area weighting.
At 1920x1080 and 10% affected pixels, 4-byte directory + 16-byte sparse records
cost about 11.61 MB decimal per frame, or 34.84 MB for three frames, before
alignment and allocator overhead; a dense extra 34 bytes costs 70.50 MB/frame.
At 3840x2160 those costs scale by four. A tile directory or bitmask + rank
could reduce dense index cost at added lookup/dispatch complexity.
Parameter blending remains cheapest; reusing specialized fields would steal
independent authored lobes; per-light procedural re-evaluation repeats
material work. Prefer a measured sparse design, with separate capacity
failure semantics and producer/consumer lifetime validation. No ABI change
approved. V2 SSS opacity is not area weight; fractional procedural coverage
now leaves that lobe explicitly unavailable rather than rewriting thickness
as an exact weight. Legacy lobe approximation remains outstanding.

## Outstanding

Full verified stock catalog and exact NIF identity fallback; projected base
early-out; special snow coverage and LOD; terrain overlay/alpha residency and
PackedSnow audit; stable material coordinates and quality filtering; exact
snow BRDF and IBL integration; true fractional layering; secondary and
transparent/multilayer ice parity; independent complete ice and terrain
runtime appearance controls; actual compilation, shader lint, in-game
diagnosis and measured savings. No new math-only helpers, accumulation,
ownership gates or protected baseline changes.
