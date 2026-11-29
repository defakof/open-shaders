# D01: temporary raster-certification A/B diagnostic

Enable developer mode and open DX12 developer settings. Leave `D01: bypass raster winner certification (unsafe diagnostic)` off for the control capture; enable for the experiment, then disable again. Restart clears the nonpersistent switch. Keep FG off and the same cell, resolution and upscaler settings. Collect OpenShaders.log after both runs (at least several seconds per state). Filter `[D01]` entries.

Only global winner certification admission is bypassed, per immutable raw publication. Actual certification is not changed. Uncertified draws use raster-local identity only; normal per-pixel validation, resource/fence checks, dimensions, and draw table bounds remain active. Reconstruction history is not reused for uncertified test frames or from them. This is not a production fix; invalid pixels may be visible. Do not enable legacy lighting.

Logging records sampled CPU admission, publication and submission statuses; it does not establish GPU completion or radiance. Existing material coverage counters are asynchronous. A valid capture with no opaque application is explicitly distinguished from a successful opaque application. If both modes fail, inspect the earliest reported rejection before altering the contract.
