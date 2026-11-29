# D13 — Native visibility and material stability diagnostics

On the D02 composition checkpoint. DX12 > Dev retains D01 and D02, both ON by default in developer mode. D14 suspends D11a: diagnostic raster evidence cannot admit reconstruction radiance history, regardless of a requested legacy D11a bit. The temporal validity comparison remains diagnostic-only. Other experimental overrides remain removed.

D13 is a display selector, not a validity override:
- Normal rendering: ordinary D02 output.
- Native pixel validity: red = missing/undecodable draw identity or draw table; blue = raw basis/participation/depth/attribute rejection or reconstruction rejection; pink = missing prepared material row; yellow = missing texture/material residency; purple = unsupported material or missing source ordinal; orange = evaluation failure; green = evaluated with direct and indirect contributions; cyan = evaluated with a missing lighting family; dark gray = no receiver or pre-raster depth/camera rejection.
- Temporal material validity changes: red = previously evaluated and now not evaluated; green = previously invalid and now evaluated; gray = unchanged; blue = no safe comparison. Uses consecutive compatible depth/motion/jitter reprojection of material status, not proof of persistent object identity; independent of radiance history acceptance. Diagnostic-only high ownership bits do not authorize rendering. No stale radiance substitution.
- Trace frame/material failures: logs frame-stamped D01/D02 and D13 stage decisions, cache revisions, unmatched rows, first missing texture path, bounded preparation rejection, queue age, material rows lost on replacement, and history admission. The view modes enable the same logging. Existing asynchronous GPU counters remain at their original sampling cadence. A generation replacement does not prove texture eviction; missing remaps and resident recipe counts are reported separately.

Views are applied at native opaque color application; later forward rendering and postprocessing/upscaling can affect their appearance. A missing whole-frame publication cannot draw a diagnostic view; consult stage logs (including failed application). The view is not a final display overlay. Diagnostic status values are negative (invalid), encoded only in view modes; they never make a failed receiver valid. Normal rendering preserves the existing material statuses. Temporal comparison is intentionally conservative on depth change or camera cut; no comparison when no valid predecessor exists.

Use stationary camera then repeat the same movement with validity and temporal views. Return to normal rendering for performance measurement. Rebuild C++ and DXIL together. No Windows build or runtime validation is claimed.

## D14 — approved non-snow scope

D11a remains suspended; D01/D02 retain their existing defaults. The new D14 selector adds native base color, world normal (encoded to 0–1), roughness, ambient occlusion, reconstructed direct diffuse and reconstructed indirect diffuse. These inspect the actual material and reconstructed-lighting publications, not legacy raster data. Magenta means invalid/missing data; valid zero radiance is black. The normal rendering path is unchanged.

The general raster material producer retains value-equal visible source rows before new work. The CPU-only binding mirrors distinguish mapped sources, valid material bindings and resident texture roles. Capacity-only regressions in visible ordinary bindings reject replacement generations; asset/format/read failures are not treated as proof that old content remains current. Incomplete visible ordinary bindings receive a bounded retry (30 frames between texture-only attempts). Trace logs report role/binding losses, failed texture reasons and examples. Existing memory and descriptor caps remain unchanged. This is not yet a full per-resource persistent residency solution: a capacity-saturated generation can defer new materials, source revisions and specialized allocation pressure still need runtime verification.

Snow-specific work is explicitly excluded: no terrain snow shader changes, projected snow evaluation changes, snow coverage diagnostic views or terrain snapshot pagination changes. The earlier general projection texture cache retention change is preserved; it does not change snow evaluation. Existing projection/terrain tracing remains observational only.

This is a source-level checkpoint. C++/DXIL compilation and in-game stability remain unverified. Do not infer that flicker is fixed from a successful commit.
