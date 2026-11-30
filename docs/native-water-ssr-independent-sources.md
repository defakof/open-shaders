# Native WaterSSR — independent source admission

Crash at NativeWaterSSR.cpp:174: a coherent primary material/direct frame may contain no static acceleration scene. WaterSSR previously dereferenced that optional scene before any secondary-geometry validation.

- Use HasSecondaryGeometry and Submitted independently. Static and character acceleration SRVs are descriptor-table entries with legal null AS descriptors; no static or character ray query executes without its source. The shared secondary-light visibility helper skips static traversal when instanceCount is zero.
- Current coherent native material is retained by the water slot through its output fence, independently of direct lighting. When direct lighting is missing, native environment-only reflection can proceed; ray-hit shading needs the current light publication. Missing primary material remains an admission failure.
- Missing optional texture banks are initialized with null views. Unused root buffer addresses are never interpreted as material/geometry data. Preserve independent character reflection materials and native environment readiness.
- No-source dispatch writes unavailable (alpha zero). Existing native return clamps internal source tags to engine validity. Static, dynamic, environment and mixed-source tags are distinct; dynamic and mixed samples do not accumulate. Geometry/material/environment/source changes require current local radiance agreement, not a global reset. Extent, camera, scope, quality, radius, encoding and frame continuity remain hard compatibility requirements.
- Counters distinguish missing material, static, character, direct, environment and no sources. No new legacy reflection fallback; the existing engine pass still supplies receiver inputs and return target.
- Static visibility absent during character secondary lighting means only resident dynamic occlusion is evaluated; it is not complete world visibility. Full per-hit occluder identity tracking and unknown-alpha parity remain follow-up work.

Windows validation: run through exterior subcell streaming, water entry/exit, loading transitions, dynamic actors reflected with absent static scene, cube-only and no-source frames. Check WaterSSR diagnostic counters, DX12 debug validation, all four quality modes and FG parity. No Windows compilation or runtime verification is claimed.
