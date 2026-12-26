# Windows support (experimental)

The driver can replace HTC's `viveVR` OpenVR driver on Windows while SteamVR's lighthouse driver continues to provide tracking and DirectMode presentation. VIVE Console does not need to run during normal use.

Tested with SteamVR 2.19.7, a wired Vive Pro 2, and an AMD Radeon RX 7800 XT. SteamVR Home and Beat Saber were exercised at 2448x1224 and 4896x2448, both at 120 Hz.

## What the Windows port provides

- Native HTC lens-distortion loading and per-eye/RGB distortion.
- Headset codec, brightness, and panel-power initialization.
- DirectMode 009 through SteamVR's lighthouse component.
- Resolution and refresh-rate selection in SteamVR settings, plus a real-time brightness slider.
- Panel ready/standby handling and clean HID worker shutdown.
- An installer (Inno Setup) that registers the replacement without replacing HTC or SteamVR binaries, plus a Start Menu switcher for moving between this driver and HTC's `viveVR`.

Runtime refresh-rate switching, eye-tracked foveation, and hidden-area mesh generation are not implemented.

## Requirements

Installing the prebuilt `Setup.exe` (recommended) requires:

- SteamVR and HTC VIVEDriver installed.
- One UAC prompt: the installer writes to Program Files and toggles the HTC service.

Building from source additionally requires Rust with the MSVC toolchain, Visual Studio C++ build tools, and PowerShell.

Keep VIVEDriver installed even when its runtime service is disabled. It provides the HTC device software and a driver to restore later.

## Install

### Prebuilt installer (recommended)

Run `VivePro2-Driver-Setup-<version>.exe` from the GitHub Releases page (CI builds it on version tags). It shows the GPL-2.0 license and an overview of what it will do, then:

- Installs to `C:\Program Files\VivePro2-Driver` by default; the destination page lets you pick another folder.
- Stops SteamVR, copies the driver, and registers it with SteamVR through `vrpathreg`.
- Disables HTC's VIVE Runtime Service so it cannot capture the headset.
- Adds the Start Menu entry **Vive Pro 2 Driver Switcher**.
- Ends with an information screen about the Start Menu switcher; click Finish to exit.

Uninstalling (Windows Settings → Apps) stops SteamVR, restores HTC's `viveVR` registration, re-enables the VIVE Runtime Service, and removes the installation folder.

### Build from source

```powershell
powershell -ExecutionPolicy Bypass -File dist/build-windows.ps1
powershell -ExecutionPolicy Bypass -File dist/install.ps1
```

`install.ps1` self-elevates, stops SteamVR, copies the package to `C:\Program Files\VivePro2-Driver` (override with `-Target`), and registers it with SteamVR through `vrpathreg`. It does not touch the HTC service — run `dist/vive-runtime.ps1` from Administrator PowerShell once (see below). The installation directory also contains `install.ps1`, `vive-runtime.ps1`, and `switch-gui.exe` for later maintenance.

## Switching between drivers

The Start Menu entry **Vive Pro 2 Driver Switcher** (or `switch-gui.exe` in the installation directory) opens a small window that reports which `viveVR` driver is currently registered and the state of HTC's VIVE Runtime Service, and switches between this driver and HTC's. Switching stops SteamVR, re-registers the chosen driver, and disables or re-enables the HTC service as needed. The window self-elevates (one UAC prompt) and logs every step.

It can also set the display resolution mode (a combo of modes 0–5, the current mode is shown in the status panel). Applying a mode writes `vivepro2.resolution` in `Steam\config\steamvr.vrsettings`; the new mode is applied when SteamVR starts. SteamVR is **only stopped when it is running** — you are warned first (including that VR applications will be closed) — and when it is not running the setting is simply written for the next start. The switcher never launches SteamVR itself. Switching from a DSC mode (4/5) down to a low mode (0–3) shows the linkbox-power-cycle warning described under Known limitations.

## Prevent VIVE Console from capturing the headset

`VIVE Runtime Service` starts HTC's server and compositor when the link box appears. Leaving it active while using the replacement can produce black output, synchronization errors, or color corruption.

Run this command once from **Administrator PowerShell**:

```powershell
powershell -ExecutionPolicy Bypass -File dist/vive-runtime.ps1
```

This stops HTC runtime processes and disables the service, including across link-box power cycles and reboots. It does not stop or disable SteamVR. The `Setup.exe` installer and the switcher perform this step automatically; the manual command is only needed for source installs.

## Recommended Windows settings

Disable **Hardware-Accelerated GPU Scheduling (HAGS)** in Windows graphics settings and reboot after changing it. On the tested AMD system, HAGS produced repeated GPU-fence failures and substantially more compositor signal-thread timeouts.

The driver's installed defaults contain only `vivepro2.*` settings; they do not override global SteamVR or per-application sections. If you need the tested async-reprojection workaround, set `"steamvr"` `disableAsync` and `disableAsyncCompositor` to `true` and `motionSmoothing` to `false` in `C:\Program Files (x86)\Steam\config\steamvr.vrsettings`, optionally adding per-application `disableAsync` sections.

Leave VIVE Console closed and start SteamVR normally. The current HAGS and HTC runtime state can be checked in PowerShell:

```powershell
Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control\GraphicsDrivers' -Name HwSchMode
Get-Service 'VIVE Runtime Service'
```

`HwSchMode = 1` means HAGS is disabled in the stored configuration.

## Display modes

Change **SteamVR Settings → Vive Pro 2 → Resolution and refresh rate**, then restart SteamVR. Runtime refresh-rate changes are deliberately not advertised.

| ID | Resolution | Refresh rate |
| --- | --- | --- |
| 0 | 2448x1224 | 90 Hz |
| 1 | 2448x1224 | 120 Hz |
| 2 | 3264x1632 | 90 Hz |
| 3 | 3680x1836 | 90 Hz |
| 4 | 4896x2448 | 90 Hz |
| 5 | 4896x2448 | 120 Hz |

Modes 1 and 5 received the most Windows testing. Mode 5 has four times as many pixels as mode 1 and increases application GPU load. Frame-timing captures showed that random reprojection was linked to compositor scheduling and the asynchronous reprojection path; changing render scale did not reliably remove it. The default async-bypass configuration is the effective control for this symptom.

Microphone noise cancellation uses the `vivepro2.noiseCancel` setting documented in `README.md`. Display brightness is controlled live by the SteamVR brightness slider. Playback volume, microphone mute, the configurable volume limit, and Sound Boost are available in the Vive Pro 2 menu and through the headset buttons.

HTC's automatic brightness is content-driven: its compositor measures scene luminance and sends private control properties to its driver. A compatible replacement therefore needs a DirectMode texture-luminance sampler; the headset's thermal ADC and basic status reports do not provide that input.

The custom display computes projection and lens distortion with the built-in pure-Rust lens model (`vivepro2.lensBackend: "htc"`, default), which evaluates the headset's factory `inhouse_lens_correction` calibration directly without `LibLensDistortion.dll` or OpenCV. Set `vivepro2.lensBackend` to `"dll"` for an A/B against HTC's `LibLensDistortion.dll`, and restart SteamVR after changing it. `lens-probe.exe` prints both the DLL and built-in model grids plus their max difference for offline verification on a connected headset.

For timing diagnostics, the driver logs `timing-props` lines in `vrserver.txt` at `Activate` (before and after `set_hmd_properties`) reporting `Prop_SecondsFromVsyncToPhotons_Float` (2001), `Prop_DisplayFrequency_Float` (2002), `Prop_SecondsFromPhotonsToVblank_Float` (2042), and `Prop_DriverDirectModeSendsVsyncEvents_Bool` (2043), plus a `timing-props values applied` line showing what the driver wrote. The driver does not write 2043. By default it writes 2001 = `0.0004` s and sets 2042 to the current mode's EDID scanout span (`active_height * H_total / pixel_clock`, ~`0.007924` s at mode 5): `vrcompositor` uses 2042 as the scanout span for its native `Late-latched rolling` two-pose compensation, and leaving `lighthouse`'s inherited `0.011` s caused motion shear. Overrides: `vivepro2.vsyncToPhotons` (`0.0004` default; `>= 0.0` = exact 2001 value; negative = legacy `1/frame_rate + extra_photon_vsync` formula) and `vivepro2.photonsToVblank` (`-1.0` default = per-mode EDID scanout span; `>= 0.0` = explicit 2042 override; `-2.0` = do not write 2042, leave inherited value). Restart SteamVR after changing.

For DirectMode 009 backend selection, `vivepro2.directModeBackend` (`"steamvr"` is default) accepts two values on Windows (restart SteamVR after changing):

- `"liquidvr009"` (self-owned AMD LiquidVR presentation): returns a native C++ `IVRDriverDirectModeComponent` implemented in `lvr009.dll` (loaded by our Rust driver from the same directory as `driver_viveVR.dll`) and sets `Prop_HasDriverDirectModeComponent_Bool` (6005) to true. **AMD GPU only**: Rust preflights loading `amdlvr64.dll` before loading `lvr009.dll`; if `amdlvr64.dll` is missing (e.g. an NVIDIA GPU) or `lvr009.dll` cannot be loaded, `GetComponent` logs a warning and falls back to native `real` pass-through. The removed `"prototype"` Rust wrapper (`DirectMode009Prototype`) and `DirectModeAdapter` wrapper (plus `crates/directmode-util`) were removed on 2026-12-24: `"steamvr"` now returns native `real` unchanged with no per-layer SRV caching or history locks. Built with MSVC against `D:\openvr\headers` (`openvr_driver.h`) and `D:\LiquidVR\inc` (`LiquidVR.h`) via `dist\build-windows.ps1` (custom paths `-LiquidVRInclude` / `-OpenVRInclude`). Allocates 3-texture shared swap sets in exact `nFormat` (`nextIndex` per set starting at 1 cycling 1,2,0 by handle membership), composites submitted layers in forward `SubmitLayer` group order (Home first, then `vrcompositor`/menu layer on top) into per-eye typeless `eyeRT` (27 storage, 29 SRGB RTV, 28 UNORM SRV) with `bounds` crop and alpha blending. Opens the hidden VIVE display through AMD LiquidVR on its current mode (mode 5 DSC 4896x2448@120 fixed; no modeset), creates **4 presentable surfaces** (`pd={28,5,2,0,0}`) and **4 per-slot `ALVRFence`s**. Render thread claims any free slot (`slotState==0`, else skips draw and increments `slotSkips`, state `3` while drawing), draws lens pass into its RTV, `ctx->Flush()`, `deviceEx->SubmitFence(0, fences[idx])`, and **only after `SubmitFence` succeeds** publishes `slotState=1` + `slotSeq` + per-slot `slotTargetQpc` (older still-unclaimed `slotState==1` slots are superseded/freed and counted in `superseded`). Dedicated worker thread runs at **`THREAD_PRIORITY_TIME_CRITICAL`** (15, matching Valve `LiquidVR::PresentThread`) in **fixed vsync-lock mode** (used when `liquidvr009HtcVsync=false` or when `SetOsEventOnVsync` fails; default HTC path below differs): bounded CV wait (5 ms before first held frame, 1.2 ms after) for a ready `slotState==1` slot (picked by min `slotSeq`); on a new frame it claims it (`slotState=2`), frees the previous held slot (`slotState` `4`->`0`), runs `fences[idx]->Wait(1000)` -> `display->Present(surface, 1, fence)` (vendor slot 15, mode 1) -> `fences[idx]->Wait(100)` -> optional `VsyncEvent(0.0)` callback, then marks slot **`4` = held** (surface never redrawn while held) rather than immediately freeing it. If no new frame is ready after the bounded wait, it **re-presents the held `holdIdx` surface** (counted as `rePresents`) so a vendor present still lands on each 120 Hz panel tick. `PostPresent` is **non-blocking** (outside mutex). `GetFrameTiming` (checked `m_nSize>=20`) sets `m_nNumFramePresents=1` with interval-measured `m_nNumMisPresented`/`m_nNumDroppedFrames` and always `m_nReprojectionFlags=0` (avoids throttle-mask overlap). Lens pass (`vivepro2.liquidvr009Lens`, default `true`) samples R, G, B each at their own `HtcLens::distort` UV (6 floats/texel LUT -> `RG32` green SRV `t1` + `RGBA32` red/blue SRV `t2`). Strict `hr == S_OK` `syncTexture` `AcquireSync(0,10)`/`ReleaseSync(0)` in `Present`. HTC-style vsync-event worker (`vivepro2.liquidvr009HtcVsync`, default `true`, `build-tag htc-vsync-1`): **INTERIM / INCOMPLETE STATE NOTE (2026-12-24, `htc-vsync-1`):** this worker improves panel vsync feed and SteamVR drop counts, but time-sensitive consumers are NOT yet reconciled with the hardware-vsync loop: render-side ATW horizon (`predSec`) still predicts the next vsync after draw rather than the actual presentation vsync (and is baked stale on `rePresents` ticks), `VsyncEvent` offset is `0.0` (includes worker wake latency), and `GetFrameTiming` under-reports scheduled repeats as `drop=0`. Do not cite this commit as fully working/intended behavior; superseded by layered V2 work. surface descriptor uses `{28,7,3,0,0}` (HTC `SHADER_OUTPUT`+`ASYNC_COMPUTE` flags) with fallback to `{28,5,2,0,0}`; creates a dedicated `presentFence` (passed to `Present` slot 15 and waited with `presentFence->Wait(2000)`, separate from render `SubmitFence` fences); creates auto-reset `CreateEventW` handle and calls ALVR display `SetOsEventOnVsync` (slot 21, `+0xa8`, `(hEvent, 0, true)` — HTC-verified slot/signature; falls back to CV loop if non-`ALVR_OK`). When active, worker blocks on `WaitForSingleObject(hVsyncEvent, 50)`, calls `VsyncEvent(0.0)` once per hardware vsync tick, updates `g_lastVsFenceQpc` (ATW horizon reference) to the vsync tick, and does at most one `Present` per tick (re-presents `holdIdx` once on ticks without a new frame, skipping render-fence wait for re-presents). Logs `htc-vsync ticks n=200 rateHz=...` every ~2.5 s and adds `wAlvrPres=` (actual ALVR Present attempts) to `window` lines. Real vsync (`vivepro2.liquidvr009RealVsync`, default `true`): Rust registers `lvr009_set_vsync_callback` calling `IVRServerDriverHost::VsyncEvent(offset)` and `hmd.rs` sets prop `2043` `true`; when `false`, `2043` is false and `vrserver` runs its legacy `PostPresent` + `2.8 ms` vsync timestamp path (no `VsyncEvent` callback from C++). C++ logs `lvr009c` (`build-tag`, per-300-present `window` stats incl. `superseded`, `rePresents`, `ftMis`, `ftDrop`, `ftPend`, and `phase` target-timing lines) into `vrserver.txt`. Whole-image 6DOF ATW (`vivepro2.liquidvr009Atw`, default `1.0` = full HTC strength, `0.0` disables): each `Present` with queued layers queries host pose once via `IVRServerDriverHost::GetRawTrackedDevicePoses` at horizon `predSec = toNextVsync + 0.4 ms` (from last post-present fence QPC modulo `vsyncPeriodSec`), computes per-eye `C = P * T * inv(P)` from `Mvd = inv(mHmdPose) * curPose` with translation scaled by strength, and runs a separate `PSAtw` pass from composited `eyeRT` into `atwTex` (RTV/SRV `R8G8B8A8_UNORM`) using an 80-byte `D3D11_USAGE_DYNAMIC` constant buffer uploaded via `Map(WRITE_DISCARD)` (avoids the ~1 ms `UpdateSubresource` render stall); `PSLens` then samples `atwSrv` (or `eyeSrv` when ATW inactive). Skips ATW draw when pose invalid or angle >15° (startup spike guard) and clamps source UV to `[0,1]` so borders stretch instead of turning black. Pose callback comes from Rust `self_009_liquidvr.rs` (`on_lvr_pose` -> host `GetRawTrackedDevicePoses` slot 6, HMD index 0). Measured on mode 5 (2026-12-24, `atw-dyn-1`, 45 s hold, `liquidvr009Atw=1.0`): last 15 windows Hz median 120.05 (119.81–120.24), `wRendMs` median 0.027 ms, `ftMis`/`ftDrop` 0 in last 15, 0 tracking losses; user confirmed ground-shake feel good.

`lvr009` high-priority device and process priority helpers (added 2026-12-24, `build-tag hp3d-1`):

- `vivepro2.liquidvr009HpDevice` (default `true`): `lvr009` creates its D3D11 device via `amdlvr64.dll` `ALVRInit(1.0.11)` factory vtable slot 5 (`D3D11CreateDeviceHP3D`, same 11-argument call as HTC `ViveVRCompositor.exe` `0x1400553d0`: adapter null, driver type `HARDWARE`, feature level `11_1`, flags `0x20`, SDK 7) instead of plain `D3D11CreateDevice`, with automatic fallback to `D3D11CreateDevice` on failure. Log line `lvr009c D3D11 device source=ALVR_HP3D_slot5` (or `D3D11CreateDevice_fallback`) in `vrserver.txt` confirms which path ran. `lvr009` also calls `timeBeginPeriod(1)` at init; note that on this Windows 26H2 machine (`GlobalTimerResolutionRequests=1`), background-process `Sleep(1)` and high-resolution waitable timers still measured ~6.556 ms median spacing even after `timeBeginPeriod(1)`.
- `vp2-prio-helper.exe` (`native/prio-helper/prio_helper.cpp`, packaged by `dist/build-windows.ps1` into `bin/win64/`): small C++ Windows service (`VivePro2PriorityHelper`, LocalSystem, auto-start) that mirrors HTC's `ViveAgentService` -> `ViveVRCompositorHelper` elevation pattern without HTC's (currently disabled) service. Elevated `install.ps1` installs/starts it, `install.ps1 -Restore` (and Inno uninstall via `-Restore`) removes it. It watches only SteamVR `vrserver.exe` (the host of `lvr009`) and `vrcompositor.exe` every 500 ms — never HTC `ViveVR*` processes — and sets + re-verifies GPU scheduling priority class `5` (`REALTIME`) and CPU `HIGH_PRIORITY_CLASS` (`0x80`, used by both HTC compositor and Valve `vrcompositor.exe`). It also best-effort enables `SeIncreaseBasePriorityPrivilege` on the target token (expected `gle=1300` `ERROR_NOT_ALL_ASSIGNED` for non-elevated UAC-filtered SteamVR tokens, which do not hold that privilege). Log: UTF-8 `C:\ProgramData\VivePro2-Driver\prio-helper.log` (before/after values and NTSTATUS, logged on startup/drift). Manual commands (elevated for install/uninstall): `vp2-prio-helper.exe --install`, `--uninstall`, `--once` (one unelevated pass over currently running targets), `--service` (SCM entry).
- Kernel notes measured/verified on `dxgkrnl.sys` (build 26300.10251): `D3DKMTSet/GetProcessSchedulingPriorityClass` requires a real `OpenProcess` handle (`GetCurrentProcess()` pseudo-handle returns `0xc0000008`); `Get` reads the same `DXGPROCESS+0x138` field `Set` writes (while `Set` also invokes KMD adapter callbacks), so reading back `5` alone does not prove KMD scheduling honors it identically for unelevated callers — compare elevated run timing metrics. Processes without an initialized `DXGPROCESS` return `0xc000000d` on `Get`/`Set`. `SetProcessSchedulingPriorityBand` is restricted to `NT SERVICE\BrokerInfrastructure` SID membership and is not used.

Layered V2 pipeline (`vivepro2.liquidvr009PipelineV2`, default `true`): splits GPU/panel platform mechanisms from timing logic, consumers, and presentation. Pure C++17 platform-independent headers in `native/vsync-core/` (`timing_core.hpp` `TimingRouter` snaps vsync events onto a fixed-period grid (`latch_photon_qpc` = current grid vblank + period + `vsyncToPhotons` for mode-1 ALVR next-vblank latch horizon), exact host `VsyncEvent` offset and pose horizon math, and `TimingLedger` implementing OpenVR `DriverDirectMode_FrameTiming` definitions; `panel_backend.hpp` `IPanelBackend` contract for vsync OS event handle, hardware vsync QPC, and present). Unit-tested via `native/vsync-core/build-tests.ps1`. Layer 1 `AlvrPanelBackend` adapts ALVR display (`SetOsEventOnVsync` event, `GetPresentStats` slot 16 with auto-detected QPC field, slot 15 `Present` with dedicated `presentFence`): `present_surface` issues vsync `Present` without waiting on the fence and `wait_last_present()` drains the previous fence right after vsync wake before drawing the next frame (at most one present in flight); AMD HP3D device + `ID3D11Multithread::SetMultithreadProtected(TRUE)` enabled. Layer 3 on render thread (`v2_composite_on_render_thread`) composites `SubmitLayer` layers in submission order into `eyeTex` (first non-`vrcompositor` layer opaque, remaining and `vrcompositor` layers alpha-blended on top; first layer `mHmdPose`/`mProjection` snapshot for ATW and version counter) and runs pre-lens luminance on a 33 ms QPC schedule (`DO_NOT_WAIT`). `Present` in V2 uses a bounded `AcquireSync(0, 1)` (1 ms timeout) on `syncTexture` (restores the acquire handshake with `syncOk` ~299/300 without long `SubmitFrameThread` stalls; `Present` max stays ~2–3 ms). Layer 4 V2 worker (`present_worker_v2_loop`) blocks on hardware vsync event, drains the previous present fence, routes through `TimingRouter`, emits `VsyncEvent` with exact host offset, spins to draw phase (`liquidvr009V2PhaseMs`, default `3.5` ms so the worker catches the current vsync's fresh composite instead of drawing ~0.25 ms before it), then renders ATW + HtcLens fused in a single `PSLensAtw` pass for `latch_photon_qpc` directly from `eyeTex` into round-robin presentable surfaces (`atwCb` `gM4.y` flag enables ATW warp, 0 bypasses to lens-only) and calls `present_surface`, recording `TimingLedger` (`m_nNumFramePresents` = ledger present count, `landedOnTarget` bound `2*period`). Measured 2026-12-25 on mode 5 DSC 120 Hz: V2 keeps ~32% reported reprojection down to 0.039%. Controlled 6-config round 2 on 2026-12-26 (~2.86 min Home windows, ATW active 100% of ticks, light frames ~99% used, tracking locked): `layered-v2-exp3-fused` + phase 3.5 ms had `rateHz` median 120.02 Hz (min 120.01, zero skipped vsyncs, `dtMs` max 8.57 ms), `newScenePct` 100.0 in every window (min/mean), `compAge` median 1.83 ms (p95 2.81 ms vs ~8.01/8.05 ms at phase 1.0), `syncOk` ~299/300, and `Present` max 1.51 ms. Subjective in-headset confirmation of fused ATW left to user check. When `liquidvr009PipelineV2=false` (or worker setup fails), falls back to `liquidvr009HtcVsync` worker or legacy loop.

## DirectMode architecture

The replacement supplies display geometry, lens distortion, and headset configuration. Tracking and poses come from the lighthouse driver (or openhouse's lighthouse replacement). With `directModeBackend="steamvr"`, `IVRDriverDirectModeComponent_009` is also SteamVR/lighthouse's native component passed through unchanged; with `"liquidvr009"`, `lvr009.dll` provides that component and owns panel presentation.

HTC's native 5K setup identifies the display as **VID 0xD222 / PID 0xAA04**, even though the HID JSON contains AA02. The replacement overrides the OpenVR EDID properties to AA04 before compositor initialization. Windows also enumerates `DISPLAY\HVRAA04`; its DisplayID 2.0 data contains the exact 4896x2448/120 Hz timing and an 8 bpp VESA DSC block. Modes 4 and 5 use **DSC version 17, 8 slices, and outputBpp 128 (8 bpp)**, matching HTC's compositor. The mode-selection sequence is also the same: `wireless,0` → `dtd,MODE` → `chipreset`. HTC's 120 Hz setup uses 0.008333 seconds from vsync to photons, matching the replacement.

The AA04 build was verified at native 5K/120 Hz: all 3,721 captured frames were presented exactly once, with six dropped frames and no late render starts or compositor updates.

The Linux DRM patches do not need a Windows rewrite. Non-desktop classification is supplied by the OpenVR display/direct-mode interfaces; DisplayID type-VII timing parsing belongs to the Windows GPU vendor driver, which already enumerates the tested modes; and the fixed DSC parameters are supplied through OpenVR properties 2110–2112. The headset EDID already contains the timing and DSC data—the Linux patches fixed kernel consumers of that data. A user-mode OpenVR driver cannot patch the Windows WDDM/EDID parser, and an EDID registry override would duplicate existing data rather than fix a vendor parser.


Optional diagnostics retained in `native/diagnostics/`: `frame-timing-probe` (cross-vendor SteamVR compositor timing CSV) and `amdlvr-panel-probe` (AMD LiquidVR-only panel/vsync probe). See `native/diagnostics/README.md` for build and safety notes. The dead-end `directmode009-proxy` and `hvr-init-probe` experiments were removed on 2026-12-24.

## Parity scope

Implemented feature state (2026-12-24):

1. **Motion compensation:** whole-image 6DOF ATW is implemented in `liquidvr009` (`liquidvr009Atw`, default `1.0`, fused into `PSLensAtw` on the V2 worker). SteamVR `motionSmoothing` is currently `false` in `steamvr.vrsettings`. Motion-vector reprojection and frame generation are not implemented yet; they are kept as workload-dependent future venues (see below), not permanently excluded by design (decision recorded 2026-12-26).
2. **Available:** headset volume, mute, volume limiting, and Sound Boost in SteamVR's Vive Pro 2 menu.
3. **Hidden-area / visibility meshes:** implemented from lens distortion (`visibilityMeshes`, default `true`). Eye tracking and eye-tracked foveation are not integrated.
4. **Automatic brightness:** scene-luminance auto-brightness is implemented (`autoBrightness`, default `true`) in `liquidvr009`; automatic luminance tuning in real game scenes is deferred to future investigation.

VIVE Console integration is covered by native replacement settings and is not a separate goal. Wireless is also absent upstream, telemetry is optional, and firmware-update/recovery tooling is not an active parity target.

### Workload-dependent motion-compensation and frame-generation venues (future consideration)

Not scheduled for implementation now.[^htc-viveconsole] Revisit only for workloads where **scene production itself** cannot hold the panel rate — whole-image ATW + the V2 hardware-vsync loop already holds 120 Hz presentation when SteamVR's `Present` composite lands each tick (`newScenePct` 100%, 120.01 Hz min in the 2026-12-26 round-2 `exp5` window). Whole-image ATW warps the whole eye image from one head pose (`dRef = 2.5f` plane approximation for translation); it cannot correct local object motion or large translation parallax.

Decision condition for returning here (measure first, then pick the smallest rung):
- Measure the workload's app `SubmitLayer` rate, V2 `newScenePct`, and `vrcompositor.txt` cumulative `Game Info` `ApplicationTime` CPU/GPU ms against the **8.33 ms** 120 Hz frame budget. Examples seen so far: Home/light scenes hold 120 Hz (`newScene` 100%, `ftDrop` 0 with ATW on) and gain nothing from FG (only latency); one heavy game (`CYBRID`) showed `ApplicationTime CPU: 11.942 ms / GPU: 11.955 ms` (~144% of the 8.33 ms budget) and another CPU-bound sample `CPU: 8.969 ms / GPU: 0.701 ms` (note: physical GPU busy % caps at 100%; SteamVR/fpsVR ">100%" figures reflect frame-time vs budget or sampling windows rather than hardware occupancy — verify which counter produced the figure before treating it as physical load). Distinguish CPU-bound misses (`ApplicationTime` CPU high, GPU low) from GPU-bound misses: optical-flow FG cannot fix a slow CPU frame rate without pacing help, and GPU-heavy FG makes an already GPU-saturated budget tighter.

Candidate venues in increasing order of cost/risk:
1. **Depth-assisted parallax ATW (smallest step, still single warped pass):** when layer depth textures are supplied (currently often `depthTex=0x0` in Home — verify non-null in target games), sample per-pixel depth to reproject translation (`Mvd` translation term currently scaled on a fixed 2.5 m plane) in `PSLensAtw` / `PSAtw`, reducing near-field sway/ground-shift feel without frame synthesis or extra frame latency.
2. **HTC-style motion-compensated warping / SteamVR motion smoothing:** HTC `ViveVRCompositor.exe` strings show `MotionEstimator`, `MotionVectors[0]/[1]`, `Left/RightMotionVector`, `Motion Ratio`, `DisableATW` (LiquidVR-based motion-vector warp). Two concrete routes:
   - Test SteamVR's own LiquidVR motion smoothing as a guarded re-test (`steamvr.motionSmoothing=true`): `vrcompositor` contains `CMotionEstimationThread@LiquidVR`. **Prior cancelled attempt (keep with reason):** an earlier in-tree attempt combining SteamVR `motionSmoothing` with custom `crates/frame-synthesis` produced visible image shift/tears and estimator shutdown on hardware, so `crates/frame-synthesis` was removed (`16b0d56`, code recoverable from git history). Re-test only behind measurement gates. Also note `SubmitLayerPerEye_t` carries color (and optional layer depth) but **no application motion vectors** — per-object MVs would have to be estimated locally or approximated from pose/depth. Log what SteamVR passes into our `GetFrameTiming` `m_nReprojectionFlags` (input value currently unmeasured) and whether `motionSmoothing` changes `SubmitLayer` cadence or expects motion-vector ATW from the driver.
   - Self-owned block motion estimation in `lvr009` via `ALVRMotionEstimator` in `D:\LiquidVR\inc\LiquidVR.h` (`Open({width,height})`, `SubmitFrames(curFrame, prevFrame, motionVectors, ...)`, `QueryMotionVectors`, macroblock size `mbWidth`/`mbHeight`, quarter-pixel block MVs) on composited `eyeTex` pairs, using MVs to warp held/reprojected frames for per-object motion rather than whole-image pose only.
3. **True frame generation (inserting synthesized frames to fill 120 Hz panel slots when app FPS drops, e.g. 60–80 -> 120 Hz):**
   - *Vendor / platform FG technologies:* AMD FSR3 FG / AFMF and NVIDIA DLSS FG / Smooth Motion (NVIDIA route belongs with the future NVIDIA backend in the NVIDIA section below, alongside NVAPI optical flow `NvOF` if available). Caveat to verify, not yet proven: our panel output bypasses DXGI swapchains (`display->Present` ALVR slot 15 on raw ALVR surfaces), so driver-level FG like AFMF/DLSS FG (which hook DXGI `Present`) likely **cannot** hook our final output — using them would require FG in a render/swapchain stage before distortion, or game-integrated FG. Vendor SDK libraries generally also want per-pixel motion vectors + depth from the game (or optical flow for MV estimation) and careful HUD handling.
   - *Self-owned compositor FG in `lvr009`:* synthesize intermediate frames from `eyeTex` + `ALVRMotionEstimator` block MVs (+ optional depth when present) into a free surface of the 4-surface ring on ticks where `sceneVersion` has not advanced (currently those ticks re-warp the held frame with fresh ATW — FG would instead warp toward an interpolated intermediate pose with scene MVs). Needs a frame of lookahead/latency budget (`compAge` ~1.8 ms today; expect ~1 extra frame latency), and **overlay/UI handling**: synthesize only the base scene layer (or exclude UI/`vrcompositor` layers from MV warp and composite `vrcompositor`/SteamVR menu layers on top *after* FG) so SteamVR menu text stays sharp and does not double/ghost — prior overlay redraw/tearing artifacts during menu-up already showed how visible separate-layer compositing artifacts are.
   - *Success criteria before adopting for any workload:* measured higher delivered new-content fps / fewer held-scene ticks without dropping `rateHz` below ~120 Hz (no 16.67 ms `dtMs` skips), user-perceived smoothness improved, and latency/ghosting cost accepted.

[^htc-viveconsole]: **Reference — how HTC's Vive Console does motion compensation / ASW** (from verified rizin/RTTI disassembly of `VIVEDriver/App/ViveVRRuntime/ViveVR/` binaries and HTC live logs on 2026-12-23; full details and VAs in `agents/motion-compensation-handoff.md` and `agents/windows-live-handoff.md` headings `4f. Vive binary motion/ATW/vsync findings`, `Step 4 HTC baseline`, and `HTC binaries' timing math (user intuition verified — numbers found in HTC binaries)`):
   - **Separate compositor process owns panel presentation:** HTC's HMD runtime (`driver_viveVR.dll` + `vive_lh`) advertises `IVRDriverDirectModeComponent_007` with display redirect `ViveLH` instead of `009` inside SteamVR `vrcompositor`. SteamVR hands frames to HTC's `ViveVRCompositor.exe`, which opens the DirectMode display itself (`AMD_DirectMode` via `amdlvr64.dll`/`ALVRInit` or `NV_DirectMode` via NVAPI) and performs panel `Present`, ATW, and ASW there. So HTC's 120 Hz pacing is owned end-to-end by one dedicated compositor process (analogous in ownership to our `lvr009` V2 worker inside `vrserver`, though HTC runs a separate process via display redirect). On NVIDIA it runs a dedicated virtual-vsync thread (`0x140071c80`, two-handle waits -> `QueryPerformanceCounter` -> posts queue event `0x20018`).
   - **Timing / prediction horizon:** `vive_lh` writes prop `2001` with per-mode extra (`0` modes 0/1/4/5, `0.00297` mode 2, `0.00332` mode 3) and leaves `2042` (`photonsToVblank`) `0.0`; `ViveVRCompositor` computes its pose-prediction horizon as `2001 + 0.5*2042 + extra_a + extra_b` (`0x14002a87f..0x14002a8d5`) from frame period `1/fps` plus optional compositor predict-time additions. Logged settings include `Flip mode: 1`, `Driver set vsync to photon : 0.008333`, `Update predict fps mode 1, time 0.033333` (predict horizon derived from mode frame period, like our mode-1 next-vblank latch).
   - **ATW is the default; ASW is opt-in and off by default in HTC's own shipping config:** `extParam.DisableATW` (default `0` = ATW on, logged `UpdateExtParam: DisableATW: %d, ForceFrameRate: %d` in `DisplaySettingHandler` alongside `extParam.ForceClientFrameRate`) is HTC's own key, independent of SteamVR `disableAsync`/`motionSmoothing`. ASW (`htcvr.EnableASW`) ships **`false`** in `ViveVRServer/config/default.vrsettings`, together with `htcvr.EnableDepthATW: false`; enabling it checks OS build, dedicated VRAM size, DXVA and DXEncoder init, and per-app content opt-in `EnableContentDepth` (`GPU supports ASW` / `ASW not supported: ...`). Server-to-compositor toggle IPC logs `Send MotionCompensationFlag to compositor %d` (6-byte `0x100a` header + flag). Live HTC settings also had `htcvr.ForceClientFrameRate: 1` and `preferFrameRate: 120`.
   - **Motion-vector pipeline shape:** `Motion::D3D11MotionCompensationHandler` / `D3D12MotionCompensationHandler` run motion-vector processing in handler mode `+0x10 == 4` with 16-px block-rounded dimensions and double-buffered per-eye resources (`+0x104` eye/frame selector), backed by vendor estimators: AMD `Motion::ALVRMotionEstimator` (loads `amdlvr64.dll` via `ALVRInit`, creates LiquidVR D3D11 device + compute context + fence, **two estimators, one per eye**, execute computes a `width * 0.03125` = `width/32` intermediate dimension and performs fence wait) and NVIDIA NvOF (`NvOFD3D11.cpp`/`NvOFD3D12.cpp`, `nvOFInit`/`nvOFExecute`, D3D11/D3D12 fences). Embedded procedure/resource names indicate **pose/depth-derived initial vectors refined by hardware motion estimation**: `DepthMapGenerator`/`DepthMap`, `InitialMotionVector`, `MotionEstimator`, `MotionVectors[0]`/`[1]`, `LeftMotionVector`/`RightMotionVector`. The final synthesis blend / frame-injection call chain was only partially traced — treat the exact interpolation weighting and scheduling as still open in the RE notes.
   - **Not geometric shear:** HTC's `htcvr.ghostCorrection` (default `true`, `Switch Ghost Corrector Type: None / Function / LUT`) is OLED **pixel-persistence** compensation in `DisplaySetting`, unrelated to geometric timewarp.

## Known limitations

- Windows support remains experimental. In `vrcompositor` 2.19.7, `steamvr.disableAsyncCompositor` is a dead key (never read via `GetBool`), and `disableAsync` is read **only per application** via `GetBool(section=<scene appKey>, "disableAsync")` — setting global `"steamvr"."disableAsync"` has no effect on `vrcompositor`. Home's section `openvr.tool.steamvr_environments` already sets `disableAsync`.
- A display-mode change requires a SteamVR restart.
- **Modes 4 and 5 (DSC) are not yank-proof.** Power-cycling the link box or unplugging the HMD cable during a DSC session leaves the headset black; tracking can stay alive. Recovery is a SteamVR restart. Modes 0–3 recover in place after a reconnect, which makes them the safer daily choice if you disconnect the headset.
- **Switching from a DSC mode (4/5) down to a low mode (0–3) can require a link box power-cycle.** After a DSC session the HMD's video bridge latches in DSC operation; low modes then stay black and no software-side fix is known (SteamVR restarts do not help, and HTC's own runtime cannot clear it either). A link box power-cycle restores all modes. Switching low → DSC is unaffected.
- SteamVR Home can be significantly more demanding at 4896x2448 than at 2448x1224.
- Vive Console and HTC OpenXR utilities require the HTC runtime service to be restored.
- The SRanipal package contains Vive Pro Eye APIs, but eye tracking and foveated rendering are not integrated into this OpenVR driver.

## GPU vendor support and NVIDIA investigation guide (untested on NVIDIA)

State as of 2026-12-24: only AMD Radeon RX 7800 XT has been tested live (`steamvr` and `liquidvr009` backends, mode 5 DSC 4896x2448@120). No NVIDIA GPU test has been run yet.

### Baseline expectations on NVIDIA
- `directModeBackend="steamvr"` returns native `real` unchanged, so SteamVR's own compositor handles panel presentation. On NVIDIA, SteamVR `vrcompositor.exe` 2.19.7 contains a dedicated NVAPI path (verified strings/symbols in binary): `CGraphicsDevice::DoNvAPIPresent`, `CGraphicsDevice::GetTimeSinceLastVsync/NvAPI`, `NvAPI::Present`, `NvAPI::WaitForPresent`, `NvAPI::DirectModeRenderWait`, `nvapi_QueryInterface` (`NvAPI_D3D_DirectModePresent`, `NvAPI_DISP_DirectModeGetPresentWaitableObject`, `NvAPI_DISP_DirectModeGetVSyncWaitableObject`, `NvAPI_D3D_GetDirectModePresentStats` with `frameIndex` and `timeOfLastVSync`, `NvAPIScanout%d` render targets, error strings `VRInitError_Compositor_FailedToCreateNvAPIRenderTargets` and `VRInitError_Compositor_NvAPISetDisplayMode`).
- `liquidvr009` currently calls `LoadLibraryA("amdlvr64.dll")` and uses AMD LiquidVR interfaces (`ALVRQueryVersion`, `ALVRDisplayInit`, `ALVRInit`); it cannot present on NVIDIA and now falls back cleanly to native pass-through.

### What is still GPU-vendor-specific even before `liquidvr009`
- Driver EDID override writes `VID 0xD222 / PID 0xAA04` and DSC properties `2110-2112` (`DSC version 17, 8 slices, 8 bpp`). On AMD's Windows WDDM driver these plus DisplayID 2.0 type-VII timings enumerated correctly. Whether NVIDIA's WDDM EDID parser enumerates mode 5 DSC (`4896x2448@120` DSC) from the same EDID is **unverified**. Do not start with presenter work before checking this on NVIDIA.
- HAGS (Hardware-Accelerated GPU Scheduling) is recommended **disabled** on the tested AMD system (`WINDOWS.md` §Windows settings above: HAGS caused repeated GPU-fence failures on RX 7800 XT). That is an AMD-specific measurement; on NVIDIA measure HAGS on vs off instead of assuming the same setting.

### Reuse map for a future self-owned NVIDIA backend
`native/lvr009/lvr009.cpp` already contains vendor-neutral D3D11 work that can be lifted unchanged:
- Shared swap-set opening and keyed-mutex handling (`syncTexture` `AcquireSync(0,10)`/`ReleaseSync(0)`), 3-texture set rotation (`nextIndex` cycling), layer compositing into `eyeRT` (storage `R8G8B8A8_TYPELESS`, sRGB RTV `DXGI_FORMAT_R8G8B8A8_UNORM_SRGB`=29 and UNORM SRV `DXGI_FORMAT_R8G8B8A8_UNORM`=28; separate `atwTex` uses UNORM 28 RTV and SRV so the ATW pass does not double sRGB-encode), forward `SubmitLayer` group order with `bounds` crop and alpha blending, and `SubmitLayerPerEye_t` field offsets (`hTexture` +0, `hDepthTexture` +8, `bounds` +16, `mProjection` +32, `mHmdPose` +96, `flHmdPosePredictionTimeInSecondsFromNow` +144, sizeof 152).
- HtcLens LUT generation in Rust (`bin/driver-vivevr/src/driver/self_009_liquidvr.rs`, `build_lut`) and D3D11 `PSLens` pass.
- Whole-image 6DOF ATW pass `PSAtw` and 80-byte dynamic `AtwCB` upload (`Map(D3D11_MAP_WRITE_DISCARD)`), 15° spike guard and UV `clamp`. Its horizon input is `g_lastVsFenceQpc` (last completed vsync QPC); on NVIDIA this must be fed from NVAPI's vsync timing source instead of LiquidVR `ALVRFence::Wait`.
- Scene luminance downsample `PSLum` (64x64 RGBA32F) + `Map(D3D11_MAP_READ|DO_NOT_WAIT)` staging readback and `lvr009_set_luminance_callback` auto-brightness path.
- Rust loader/callback glue (`self_009_liquidvr.rs`) is itself vendor-neutral once the `amdlvr64.dll` preflight is factored into the AMD branch: it loads a sibling DLL via `libloading` and uses only C exports (`lvr009_create`, `lvr009_set_vsync_callback`, `lvr009_set_luminance_callback`, `lvr009_set_pose_callback`, `lvr009_set_atw_param`), plus host `IVRServerDriverHost` `VsyncEvent` and `GetRawTrackedDevicePoses` (slot 6, index 0 HMD raw pose — verified matching `mHmdPose`).

AMD-specific parts that a NVIDIA presenter must replace:
- `ensure_liquidvr_locked` and worker present loop: LiquidVR `manager` vtable slots `0` (CreateManager), `9` (EnumerateDisplays, hidden visibility `2`), enumerator `4` + info slots `3/5/6` (session, EDID, adapter), `manager` slot `10` (OpenDisplay), `display` slots `9` (Open), `11` (GetDisplayMode), `13` (CreatePresentableSurface with `pd={28,5,2,0,0}`), `15` (`Present(surface, mode=1, fence)`), and `deviceEx` `CreateFence`/`SubmitFence` + `ALVRFence::Wait`.

On NVIDIA, candidate panel present/timing sources are NVAPI DirectMode (`NvAPI_D3D_DirectModePresent` with `NvAPIScanout` or swap-chain back buffers and `NvAPI_DISP_DirectModeGetVSyncWaitableObject` / `GetPresentWaitableObject` event handles for vsync completion QPC, plus `NvAPI_D3D_GetDirectModePresentStats` for `frameIndex`/`timeOfLastVSync` to feed `GetFrameTiming` and the ATW horizon). Keep `Prop_DriverDirectModeSendsVsyncEvents_Bool` (2043) consistent with whether the backend actually calls `VsyncEvent`. A clean approach is a sibling `nvr009.dll` implementing the same `lvr009_*` C ABI, with `self_009_liquidvr.rs` parameterized by DLL name and skipping the `amdlvr64.dll` preflight for it.

### First-session checklist for an NVIDIA machine
1. Build with `dist\build-windows.ps1` (`-LiquidVRInclude` and `-OpenVRInclude` overridable; `lvr009.dll` is only packaged/needed for AMD). Verify `viveVR` registration via `vrpathreg` and `VIVE Runtime Service` stopped/disabled per earlier sections.
2. Run with `directModeBackend="steamvr"`, `visibilityMeshes=false` for clean baseline. Record `timing-props` lines (props 2001/2002/2042/2043) and confirm mode 5 (or fallback mode 1 non-DSC 2448x1224@120 first if mode 5 DSC fails to enumerate on NVIDIA EDID). Non-DSC modes 0/1 avoid DSC EDID driver risk on first boot.
3. Capture `native/diagnostics/frame-timing-probe` CSV and `vrcompositor.txt` (`NvAPI` lines, `[NvAPI] Current headset frequency`, `Late-latched rolling` lines — note native `Late-latched rolling` in `vrcompositor` runs when prop `2042` (`photonsToVblank`) > 0, independent of vendor present API; check whether native late-latch already handles rotation on `steamvr` before adding ATW there).
4. Only after native NVIDIA baseline presents cleanly, prototype the `nvr009` presenter behind the existing C ABI and verify `mHmdPose` vs host `GetRawTrackedDevicePoses` angle/position deltas (expected <0.6 mm and <0.12 deg difference in same frame) before enabling ATW.

## Restore HTC's driver and VIVE Console

If you installed with `Setup.exe`, simply uninstall it: it stops SteamVR, restores HTC's `viveVR` registration, and re-enables the service for you. For source installs, close SteamVR, then run from the repository:

```powershell
powershell -ExecutionPolicy Bypass -File dist/vive-runtime.ps1 -Enable
powershell -ExecutionPolicy Bypass -File dist/install.ps1 -Restore
```

Run the first command from **Administrator PowerShell**. It restores `VIVE Runtime Service` to Automatic startup. The second command registers HTC's `viveVR` driver again. Start VIVE Console and allow its normal startup sequence to complete before using SteamVR with HTC's driver.
