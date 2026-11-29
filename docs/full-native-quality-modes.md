# Full Native quality presets

Reference: 17aa06e3579dfa8e71cc566931856144a489cf4e. Legacy shadow Quality ID 1: full logical grid, checkerboard, radius 1, filter traced samples false, recursive blend 2, clamp false, emitter .65. Legacy Performance ID 3: half logical dimensions, checkerboard, radius 2, filter traced samples true, recursive blend 4, clamp true, emitter .15.

Full Native uses a separate FullNativeQualityMode setting. Missing setting migrates legacy 1 to Medium (1), legacy 3 to Performance (6). Raw (4) and Quality (5) are new IDs. Legacy shadow settings remain independent.

Raw and Quality use the complete internal grid, emitter .65 (same sampling policy). Raw passes through current signals. Quality stores unblended current signals and accepts only the immediately preceding compatible frame; blend 2. Medium keeps legacy Quality. Performance keeps legacy Performance sampling and uses Medium reconstruction (radius 1, filter false, blend 2, clamp false). Water uses its own engine target extent and reads previous sparse signals for Quality.

Runtime diagnostics report effective internal and packed trace dimensions, checkerboard, spatial and temporal configuration and history admission. Production compilation and runtime testing are required; static source inspection does not establish GPU correctness.
