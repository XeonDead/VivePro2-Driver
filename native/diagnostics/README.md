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

## Removed dead-end experiments (2026-12-24)

Two research probes whose outcomes were conclusively negative for the driver were removed from the tree (recoverable from git history if ever needed for reference):

- `directmode009-proxy`: wrapped stock HTC `driver_viveVR.dll` translating DirectMode 009 submit layers to HTC's 007 layout. It operated, but did not resolve measured jitter, and is not used by the replacement driver.
- `hvr-init-probe`: explored `ViveVR_api.dll` `HVR_Init` and the compositor named-pipe protocol. `HVR_Init` alone did not provide a standalone display path; HTC's server, compositor protocol and GPU DirectMode initialization remained required. The useful discovery from that line of work (panel power-on via `vive-hid`) is implemented directly in `crates/vive-hid` and the driver.
