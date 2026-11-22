# Future plan: per-draw path restructuring (Evergreen, 68k)

Status: planned, not started (2026-11-23). Baseline: branch `evergreen` at
7d08299, minigl.library 29.1, GLQuake (RadeonGL-GLQuake 1.5.1) demo1
640x480x16 at 33.3 fps on an A4000 68060/50 with Prometheus VRAM NonSerial and
MuFastROM.

## Why

Each array or immediate draw is handled twice:

1. At draw time: `PrepareScreenAppend` captures or patches the GL state into a
   header of 43 or more dwords (`CapturePendingDrawState`,
   `R68KPatchCaptureTexture`). `EgArraysDraw` then copies that header (or the
   texture-only words) into a record in `slot->records`.
2. At submit: `EgEmitBatch` walks the records, compares each header with the
   previous one (the fast and full paths), and only then writes PM4 packets.
   It replays texture and shader setups and binds constants (`Draw`,
   `ArraysTail`, `EmitTexture`, `EgCtxReg`, `Replay`).

Profile of the current build (prof26, 7156 samples, perf build):

| Part | Samples | Share of frame |
|---|---|---|
| EgArraysDraw (profiler clock reads excluded) | ~460 | 6.4% |
| Draw, ArraysTail, EgArraysOp | 260 | 3.6% |
| Capture/patch (capture, PrepareScreenAppend, texture patch, TextureState) | ~300 | 4.2% |
| Emission (EgEmitBatch, EmitTexture, EgCtxReg, BindShaders, CpResolveSurface) | ~310 | 4.3% |
| Pointers, residency, texture sync | ~210 | 3% |
| **Per-draw CPU total** | **~1540** | **~21%** |

What stays whatever the library does: Quake's own code (~45%) and the bus writes
into VRAM (~13%, 500 ns a long, see `vbw` below).

## Expected gain

- Removing a third to a half of the per-draw CPU work gives 7-10% of the frame:
  **+2 to +3.5 fps** (about 35.5-37 fps).
- Ceiling, if per-draw CPU work were zero: about 42 fps (33.6 / 0.79).
  Not reachable.

## Design

- Emit PM4 directly at draw time into the staging buffer (already written
  through to its VRAM slot, `EG_CP_MIRROR`), instead of building records that
  are parsed again at submit.
- Keep a hardware state shadow (registers, resources, samplers, shaders,
  constants) that persists across the batch. A draw then emits only the
  registers that changed, as a delta from the shadow, not via a 43-dword
  header compare.
- Cache command blocks per GL state key (shader pair, blend/depth/raster words,
  texture resource words) and replay them on a hit. This generalises today's
  `TexReplay` and shader setup replay.
- GL entry points mark dirty bits per state group (texture units, blend,
  depth, raster, matrices) rather than bumping one global serial. This
  replaces the capture cache with its texture-only and matrix patches.
- Keep the Radeon3D record path for what still needs it: two-pass
  multitexture, the old screen-space path, and clears and presents.

## Stages (each one behind a switch, the current path stays default)

1. Measure: line-level profile of the per-draw functions (stabs map, see
   below) to confirm where the duplicated work really sits.
2. Dirty bits per state group next to the semantic serial (no behaviour
   change); verify that they agree with the serial on the suite and demo1.
3. Direct PM4 for `EgArraysDraw` (array draws) only, switch `MGLEgDirect`.
4. Direct PM4 for immediate mode (`EgDirectBegin`/`AddVertex`/`EgDirectEnd`).
5. Remove the record path for those draws once stages 3 and 4 hold.

Gate for every stage: the full suite (`PI0:mgldiag/runsuite`, 49 PASS / 1 SKIP
/ 0 FAIL), demo1 fps A/B (scratchpad `ab.sh`, at least 2 rounds, guarded
against a resident old library), and a photo of demo1 for the visual check.

## Risks

- It replaces the state tracking that most of this project's bugs lived in:
  mip completeness, texture-only patches, matrix-only constants, persisted
  state across buffers (`PersistOk`, `EgDispatchStale` re-emission).
- Two-pass multitexture, capture cache invalidation on texture residency
  changes, and the 2D driver touching engine state between buffers must stay
  correct.
- Code placement: the 68060 build is sensitive to where code lands. The same
  source built with `DEBUG_OUTPUT=0` runs 5% slower (31.3-31.7 vs 33.3 fps)
  only because runtime_shim/math_shim/libgcc move by 688 bytes. Every stage
  must be A/B tested, and a gain or loss under ~2% is not real until it holds
  in both orders.

## Related open item

A quiet release build (no diagnostic lines on the client's console) needs that
placement sensitivity solved first: find which cache-set conflict the shift
causes (hot data or code), then align or place the affected objects explicitly.

## Tools from the 2026-11-22 sessions (scratchpad, not in the repo)

- `vbw`: VRAM bandwidth test. Writes take ~500 ns a long, reads ~2 us, and
  stores interleaved with CPU work almost fully overlap.
- `prof/an3.py` and `prof/stabmap.py`: profile sample histogram by function,
  and by source line through stabs (build the perf objects with `-g`; the code
  is identical).
- Perf section timers (`EGT_*`, sections 1-15) are only active while
  `QuakeProfile` is set, and the sections nest (present contains submit,
  which contains emit).
