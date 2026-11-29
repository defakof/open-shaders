# Full Native positive-validity diagnostics (D02 checkpoint)

Developer mode / DX12 / Dev. Every checkbox ON treats the named logical predicate as positive; OFF restores the original check. Session-only. D01 and D02 default ON; new switches default OFF. The engine-frame mask is latched once at the first camera/raster observation, then retained in raw publication and supplied to NativePBR and reconstruction. No composition, forward rendering or upscaler execution-route migration. No legacy fallback.

| Switch | Override |
| --- | --- |
| D01 | Global winner admission, never certification |
| D02 | RT0 full mask, not blending or material writes |
| D03 | All eight targets, still require slots 3–7 and main depth |
| D04 | Previous camera mismatch, only finite matrices; reset temporal history |
| D05 | CPU geometry observation for recognized writers; raster-local only, material may still be unavailable |
| D06 | Raw/final depth numerical agreement; finite depth still required |
| D07 | Participation witness value |
| D08 | Basis presence flags; finite attributes still required |
| D09 | Cubemap streaming grid; prefer real attached engine scope |
| D11a | Diagnostic-history rejection |
| D11b | History scene pointer identity |
| D11c | History geometry revision |
| D11d | History scene material revision |
| D11e | History raster material revision |
| D12 | Retry a nonquarantined runtime FSR failure without latching/downgrade; never claim dispatch succeeded |

D03/D05 recover only recognized original raster draws with valid material MRT replacement, depth and bounded primitive encoding. Such draws do not certify exact scene correspondence or global winner status; D01 may be required to admit their frame. Pixel overrides suppress optional ray correspondence; both NativePBR and reconstruction use the same mask. History still requires matching mask, consecutive frames, valid camera/motion/jitter, compatible dimensions, producer safety and shader-level surface checks. D12 is a failure-policy diagnostic, not a successful output override.

Do not bypass absent/incorrect shader ABI, actual material MRT or depth-resource binding, blend/coverage semantics, unsupported topology or range encoding, draw-table bounds, missing scope/camera/resource, format/layout, residency, slot availability, device health, fence validity or ownership. D10 DALC/cubemap and independent environment contributions require explicit validity-aware producer contracts; no fabricated zero ambient or nonexistent environment resources. Empty draws, optional ray-identity allocation and material-property-specific availability need separate producer/consumer changes, not a forced positive boolean.

Rebuild both native DXIL and plugin together. Inspect [NativeGate] mask and recovered counters, [D01] and [D02] logs. Test D01/D02 defaults, then each added switch independently ON/OFF/ON in the same scene; changes become effective next frame. No Windows build or runtime result is implied by this source checkpoint.
