# Native Windows diagnostics

These tools are **not required by the replacement driver** and are not installed by `dist/install.ps1`. Build outputs under `bin` and `build` directories are gitignored.

The driver replaces the HMD display component (lens model + geometry) and can optionally replace DirectMode 009 (`liquidvr009`, AMD GPU only). Tracking comes from SteamVR's lighthouse driver or openhouse's lighthouse replacement, and `vive-hid` handles headset USB/HID configuration directly.

## Compositor frame-timing probe (cross-vendor)

`frame-timing-probe` connects to a running SteamVR instance as a background application and writes `IVRCompositor_029` frame timings to CSV: pre/post-submit GPU work, compositor CPU/GPU stages, present and submit intervals, update/render offsets, presentation counters, headset position, and angular velocity. It is read-only and does not change headset initialization or rendering settings. Useful on both AMD and NVIDIA systems.

Build and capture from the repository root:

```powershell
powershell -ExecutionPolicy Bypass -File native/diagnostics/frame-timing-probe/build.ps1
native/diagnostics/frame-timing-probe/bin/frame-timing-probe.exe --seconds 60 --output native/diagnostics/frame-timing-probe/bin/capture.csv
```

The probe targets `IVRCompositor_029` (method slot 11) as shipped in SteamVR 2.19. Verify the ABI slot against headers if SteamVR's compositor interface version changes. Known result from 2026-12-23 AMD testing: native `Late-latched rolling` depends on prop `2042` (`photonsToVblank`) > 0; per-application `steamvr` `disableAsync` is read by `vrcompositor` only from the current scene app section (not global `"steamvr"`).

## AMD LiquidVR panel probe (AMD GPU only)

`amdlvr-panel-probe` is a standalone non-OpenVR test of `amdlvr64.dll` D2D panel presentation and vsync events on a connected VP2. It **requires an AMD GPU** (loads `amdlvr64.dll`) and AMD's `LiquidVR.h` (`-LiquidVRInclude`, default `D:\LiquidVR\inc`; the proprietary header is not included in this repository). Vendor D2D vtable slots (`ALVRDisplayInit` manager/display interfaces) were recovered from `ViveDisplayChecker.exe` and `vrcompositor.exe` disassembly on 2026-12-23. This probe is **not applicable to NVIDIA GPUs**; it documents the AMD call sequence used by `native/lvr009` (`lvr009.dll`).

Run ONLY with SteamVR fully stopped and `VIVE Runtime Service` stopped/disabled: LiquidVR display `Open` is exclusive and conflicts with `vrcompositor`'s own LiquidVR session. The probe does not change display modes or DSC state. It opens the hidden display on its current mode, reads `GetDisplayMode` (validates struct layout), creates two presentable surfaces, and (unless `--no-present`) presents black for `--warmup` seconds (default 3 s — panel needs ~2.5 s after open to light up) before alternating dim colors (1 s per color, default 4 s total, capped at 30 s), then presents black cleanup frames and disables the vsync event.

```powershell
powershell -ExecutionPolicy Bypass -File native/diagnostics/amdlvr-panel-probe/build.ps1
native/diagnostics/amdlvr-panel-probe/bin/amdlvr-panel-probe.exe --no-present
native/diagnostics/amdlvr-panel-probe/bin/amdlvr-panel-probe.exe --seconds 4
```

## AMD LiquidVR motion-estimation probe (AMD GPU only, offscreen)

`lvr-me-probe` tests `ALVRMotionEstimator` (LiquidVR's wrapper around AMD Media Framework `AMFVideoMotionVectorUVE`, loaded via `amfrt64.dll`) **displayless**: it never opens `ALVRDisplay` and performs no modeset, so it can run alongside SteamVR. It measures NV12 `ALVRSurface` wrapping via `OpenSharedSurface`, MV `ALVRBuffer` creation via `ALVRComputeContext::CreateBuffer`, decodes MV values from three known synthetic translations, and benchmarks serial, pipelined, and interleaved L/R job throughput. Requires AMD GPU and `D:\LiquidVR\inc\LiquidVR.h`.

```powershell
powershell -ExecutionPolicy Bypass -File native/diagnostics/lvr-me-probe/build.ps1
native/diagnostics/lvr-me-probe/bin/lvr-me-probe.exe --width 1224 --height 1224 --iters 400
```

Measured on RX 7800 XT (driver `26.12.1`) on 2026-12-26 (400-pair runs; logs also saved under `C:\Temp\vp2-captures\lvr-me-probe-*.log` at measurement time):

- `CreateMotionEstimator(deviceEx, cfg, &me)` requires non-null `pConfigDesc` (`ALVR_INVALID_ARGUMENT` otherwise; contents unused). `me->Open({w,h})` works displayless; `GetDesc` at `1224x1224` and `2448x2448`: `max=4096x4096`, `mb=16x16`, `region=8x8`, `precision=1/4`.
- Inputs must be **NV12 (`DXGI_FORMAT_NV12`)** D3D11 `ALVRSurface`s — RGBA surfaces fail inside `ConvertALVRSurfaceToAMFSurface` (`"Non-NV12 surface submitted as input"`). RGB->NV12 Y+UV conversion pass (two small RT passes at `1224x1224`, EVENT-query drain timing) averaged `0.066 ms` wall/pipelined per pass and `~0.001 ms` CPU recording.
- `motionVectors` output `ALVRBuffer`: plain D3D11 buffer created with `CreateBuffer` using `cpuAccessFlags = ALVR_CPU_ACCESS_READ` (`0` fails in `CreateCpuMappedSharedBuffer` with `ALVR_FAIL`), `bufferFlags = SHADER_INPUT|SHADER_OUTPUT`, `apiSupport = ALVR_RESOURCE_API_D3D11` -> `GetApiResource(3)` and `(1)` both return `ID3D11Buffer*` (allocated `ByteWidth` rounded up from `GetSize()`), and `R16G16_SINT` typed SRV creation succeeds (raw SRV fails without raw-view misc flag). Allocated D3D11 `ByteWidth` is larger than logical `GetSize()`; active MV payload is packed `ceil(W/16) * ceil(H/16) * 32` bytes.
- MV layout and sign: packed `ALVRMotionVectorForMB` (`4` × `8`-byte `{int16 x, int16 y, uint32 pad}` = `32` bytes per 16×16 macroblock, `regions[2][2]` sub-vectors) row-major over `ceil(W/16) x ceil(H/16)` macroblocks (`2448^2` -> `153*153*32 = 749088` byte exact span). Dominant vector for pure shift `(dx, dy)` is `(-4*dx, -4*dy)` raw int16 (quarter-pixel backward displacement `prev_px - cur_px = raw / 4`): `(+16,0) -> (-64,0)` on 98.1% of 16-byte chunks, `(0,+12) -> (0,-48)` on 98.6%, `(-24,+8) -> (+96,-32)` on 95.0%.
- Blocking behavior (verified in `amdlvr64.dll` disassembly): `QueryMotionVectors` sleeps/retries up to 100x (`Sleep(1)` + AMF `QueryOutput`) and returns the *completed* job's ID via `*jobID`; `SubmitFrames` similarly retries `SubmitInput` up to 100x on input-full (`0x19`). Neither may run on render or present-worker critical threads. `SubmitFrames` CPU itself averages `0.049-0.072 ms` when pipelined.
- Throughput at `1224x1224` (exact 2:1 downscale of `2448x2448` `eyeTex`): serial R=1 cycle `6.67 ms`/job; one ME instance interleaved L/R jobs pipelined at depth 8: **`3.66 ms` per L+R pair (`~273` pairs/s, `avgSubMs` `0.049`)**. Two separate ME instances pipelined: `4.42 ms`/pair. At full `2448x2448`: single-instance interleaved L/R `10.40 ms`/pair (`~96` pairs/s) — exceeds the `8.33 ms` 120 Hz budget alone, so half-eye ME resolution is required on RX 7800 XT.

## AMD AMF frame-rate-conversion probe (`AMFFRC`, AMD GPU only, offscreen)

`lvr-frc-probe` loads `C:\Windows\System32\amfrt64.dll` directly (no `D:\LiquidVR` header needed), creates an offscreen D3D11 device on an AMD adapter (`VendorId=0x1002`) and AMF `AMFContext` (`InitDX11`, slot 18), and tests the driver-bundled `AMFFRC` component (AMD's desktop frame-rate conversion engine, which also embeds FidelityFX frame generation). It never opens `ALVRDisplay` and is safe to run while SteamVR is running.

The current `probe.cpp` feeds barcode-tagged, horizontally moving BGRA frames wrapped fresh per submit via `CreateSurfaceFromDX11Native` (slot 49), handles `AMF_INPUT_FULL` (`25`) with inline output drain, and prints exact output PTS, recovered barcode input index, bar blend intensity, moving-square centroid, and `FRCFallbackOutput` interface-surface metadata. This is how the `AMFFRC` 1-in-1-out direct-query behavior, 4-input-frame content lag, and native-vs-FFX interpolation results recorded in `WINDOWS.md` were measured on 2026-12-26.

```powershell
powershell -ExecutionPolicy Bypass -File native/diagnostics/lvr-frc-probe/build.ps1
native/diagnostics/lvr-frc-probe/bin/lvr-frc-probe.exe
```

Important ABI facts (verified by disassembly and live calls, not 2018 header slot guesses): `AMFFactory` has no `Release` method (slot 0 `CreateContext`, slot 1 `CreateComponent`); `AMFInterface` slot 0 is `Acquire`, slot 1 `Release`, slot 2 `QueryInterface`; `AMFFRC` property slots are `3` `SetProperty`, `4` `GetProperty`, `6` `GetPropertyCount`, `7` `GetPropertyAt`, `14` `GetPropertyInfo(name)`, `15` `GetPropertyInfoAt(index)`; `Init`/`SubmitInput`/`QueryOutput`/`Terminate` are slots `17`/`22`/`23`/`19`. `SubmitInput` converts input `AMFSurface` memory type **in place** (`Convert` slot 15) and rejects resubmitting an already-converted wrapper (`AMF_INVALID_DATA_TYPE` = `28`), so wrap fresh per submit.

## Removed dead-end experiments (2026-12-24)

Two research probes whose outcomes were conclusively negative for the driver were removed from the tree (recoverable from git history if ever needed for reference):

- `directmode009-proxy`: wrapped stock HTC `driver_viveVR.dll` translating DirectMode 009 submit layers to HTC's 007 layout. It operated, but did not resolve measured jitter, and is not used by the replacement driver.
- `hvr-init-probe`: explored `ViveVR_api.dll` `HVR_Init` and the compositor named-pipe protocol. `HVR_Init` alone did not provide a standalone display path; HTC's server, compositor protocol and GPU DirectMode initialization remained required. The useful discovery from that line of work (panel power-on via `vive-hid`) is implemented directly in `crates/vive-hid` and the driver.
