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

For DirectMode 009 A/B testing, `vivepro2.directModeBackend` (`steamvr` is default pass-through) accepts three values (restart SteamVR after changing):

- `"prototype"`: installs our own Rust `IVRDriverDirectModeComponent_009` vtable on `HmdDriver` wrapping the underlying 009 presenter and logging `dm009` telemetry in `vrserver.txt` (swap set sizes/handles, per-frame layer counts, `flHmdPosePredictionTimeInSecondsFromNow`, `real.Present` CPU times, `PostPresent` throttling, `GetFrameTiming` flags, `syncTexture` open/mutex checks). Note: on this setup `lighthouse` returns null for `_009`, so `prototype` only activates when an underlying 009 component exists.
- `"liquidvr009"` (experimental self-owned presentation, build tag `vsync-lock-1`): returns a native C++ `IVRDriverDirectModeComponent` implemented in `lvr009.dll` (loaded by our Rust driver from the same directory as `driver_viveVR.dll`) even when underlying `_009` is null, and sets `Prop_HasDriverDirectModeComponent_Bool` (6005) to true. Built with MSVC against `D:\openvr\headers` (`openvr_driver.h`) and `D:\LiquidVR\inc` (`LiquidVR.h`) via `dist\build-windows.ps1` (custom paths `-LiquidVRInclude` / `-OpenVRInclude`). Allocates 3-texture shared swap sets in exact `nFormat` (`nextIndex` per set starting at 1 cycling 1,2,0 by handle membership), composites submitted layers in forward `SubmitLayer` group order (Home first, then `vrcompositor`/menu layer on top) into per-eye typeless `eyeRT` (27 storage, 29 SRGB RTV, 28 UNORM SRV) with `bounds` crop and alpha blending. Opens the hidden VIVE display through AMD LiquidVR on its current mode (mode 5 DSC 4896x2448@120 fixed; no modeset), creates **4 presentable surfaces** (`pd={28,5,2,0,0}`) and **4 per-slot `ALVRFence`s**. Render thread claims any free slot (`slotState==0`, else skips draw and increments `slotSkips`, state `3` while drawing), draws lens pass into its RTV, `ctx->Flush()`, `deviceEx->SubmitFence(0, fences[idx])`, and **only after `SubmitFence` succeeds** publishes `slotState=1` + `slotSeq` + per-slot `slotTargetQpc` (older still-unclaimed `slotState==1` slots are superseded/freed and counted in `superseded`). Dedicated worker thread runs at **`THREAD_PRIORITY_TIME_CRITICAL`** (15, matching Valve `LiquidVR::PresentThread`) in **fixed vsync-lock mode**: bounded CV wait (5 ms before first held frame, 1.2 ms after) for a ready `slotState==1` slot (picked by min `slotSeq`); on a new frame it claims it (`slotState=2`), frees the previous held slot (`slotState` `4`->`0`), runs `fences[idx]->Wait(1000)` -> `display->Present(surface, 1, fence)` (vendor slot 15, mode 1) -> `fences[idx]->Wait(100)` -> optional `VsyncEvent(0.0)` callback, then marks slot **`4` = held** (surface never redrawn while held) rather than immediately freeing it. If no new frame is ready after the bounded wait, it **re-presents the held `holdIdx` surface** (counted as `rePresents`) so a vendor present still lands on each 120 Hz panel tick. `PostPresent` is **non-blocking** (outside mutex). `GetFrameTiming` (checked `m_nSize>=20`) sets `m_nNumFramePresents=1` with interval-measured `m_nNumMisPresented`/`m_nNumDroppedFrames` and always `m_nReprojectionFlags=0` (avoids throttle-mask overlap). Lens pass (`vivepro2.liquidvr009Lens`, default `true`) samples R, G, B each at their own `HtcLens::distort` UV (6 floats/texel LUT -> `RG32` green SRV `t1` + `RGBA32` red/blue SRV `t2`). Strict `hr == S_OK` `syncTexture` `AcquireSync(0,10)`/`ReleaseSync(0)` in `Present`. `SetOsEventOnVsync` is not used. Real vsync (`vivepro2.liquidvr009RealVsync`, default `true`): Rust registers `lvr009_set_vsync_callback` calling `IVRServerDriverHost::VsyncEvent(offset)` and `hmd.rs` sets prop `2043` `true`; when `false`, `2043` is false and `vrserver` runs its legacy `PostPresent` + `2.8 ms` vsync timestamp path (no `VsyncEvent` callback from C++). C++ logs `lvr009c` (`build-tag`, per-300-present `window` stats incl. `superseded`, `rePresents`, `ftMis`, `ftDrop`, `ftPend`, and `phase` target-timing lines) into `vrserver.txt`. Whole-image 6DOF ATW (`vivepro2.liquidvr009Atw`, default `1.0` = full HTC strength, `0.0` disables): each `Present` with queued layers queries host pose once via `IVRServerDriverHost::GetRawTrackedDevicePoses` at horizon `predSec = toNextVsync + 0.4 ms` (from last post-present fence QPC modulo `vsyncPeriodSec`), computes per-eye `C = P * T * inv(P)` from `Mvd = inv(mHmdPose) * curPose` with translation scaled by strength, and runs a separate `PSAtw` pass from composited `eyeRT` into `atwTex` (RTV/SRV `R8G8B8A8_UNORM`) using an 80-byte `D3D11_USAGE_DYNAMIC` constant buffer uploaded via `Map(WRITE_DISCARD)` (avoids the ~1 ms `UpdateSubresource` render stall); `PSLens` then samples `atwSrv` (or `eyeSrv` when ATW inactive). Skips ATW draw when pose invalid or angle >15° (startup spike guard) and clamps source UV to `[0,1]` so borders stretch instead of turning black. Pose callback comes from Rust `self_009_liquidvr.rs` (`on_lvr_pose` -> host `GetRawTrackedDevicePoses` slot 6, HMD index 0). Measured on mode 5 (2026-12-24, `atw-dyn-1`, 45 s hold, `liquidvr009Atw=1.0`): last 15 windows Hz median 120.05 (119.81–120.24), `wRendMs` median 0.027 ms, `ftMis`/`ftDrop` 0 in last 15, 0 tracking losses; user confirmed ground-shake feel good.

## DirectMode architecture

The replacement supplies display geometry, lens distortion, and headset configuration. SteamVR's lighthouse driver supplies tracking, poses, swap textures, and `IVRDriverDirectModeComponent_009`.

HTC's native 5K setup identifies the display as **VID 0xD222 / PID 0xAA04**, even though the HID JSON contains AA02. The replacement overrides the OpenVR EDID properties to AA04 before compositor initialization. Windows also enumerates `DISPLAY\HVRAA04`; its DisplayID 2.0 data contains the exact 4896x2448/120 Hz timing and an 8 bpp VESA DSC block. Modes 4 and 5 use **DSC version 17, 8 slices, and outputBpp 128 (8 bpp)**, matching HTC's compositor. The mode-selection sequence is also the same: `wireless,0` → `dtd,MODE` → `chipreset`. HTC's 120 Hz setup uses 0.008333 seconds from vsync to photons, matching the replacement.

The AA04 build was verified at native 5K/120 Hz: all 3,721 captured frames were presented exactly once, with six dropped frames and no late render starts or compositor updates.

The Linux DRM patches do not need a Windows rewrite. Non-desktop classification is supplied by the OpenVR display/direct-mode interfaces; DisplayID type-VII timing parsing belongs to the Windows GPU vendor driver, which already enumerates the tested modes; and the fixed DSC parameters are supplied through OpenVR properties 2110–2112. The headset EDID already contains the timing and DSC data—the Linux patches fixed kernel consumers of that data. A user-mode OpenVR driver cannot patch the Windows WDDM/EDID parser, and an EDID registry override would duplicate existing data rather than fix a vendor parser.

`native/diagnostics/directmode009-proxy` is a separate diagnostic experiment for HTC's older DirectMode 007 interface. It is not required by the replacement and is not installed by `dist/install.ps1`.

`native/diagnostics/hvr-init-probe` contains initialization and compositor-protocol probes used during reverse engineering. These diagnostics are also unnecessary for normal use.

## Parity scope

Current feature priorities are:

1. **High:** motion compensation/async presentation correctness.
2. **Available:** headset volume, mute, volume limiting, and Sound Boost in SteamVR's Vive Pro 2 menu.
3. **Planned:** eye tracking, eye-tracked foveation, and hidden-area mesh support.
4. **Lower priority:** opt-in automatic brightness.

VIVE Console integration is covered by native replacement settings and is not a separate goal. Wireless is also absent upstream, telemetry is optional, and firmware-update/recovery tooling is not an active parity target.

## Known limitations

- Windows support remains experimental; some dropped frames and compositor signal-thread warnings remain. Async reprojection is not disabled by the driver defaults; set `steamvr.disableAsync` (or a per-application `disableAsync` section) in `steamvr.vrsettings` if you need that workaround.
- A display-mode change requires a SteamVR restart.
- **Modes 4 and 5 (DSC) are not yank-proof.** Power-cycling the link box or unplugging the HMD cable during a DSC session leaves the headset black; tracking can stay alive. Recovery is a SteamVR restart. Modes 0–3 recover in place after a reconnect, which makes them the safer daily choice if you disconnect the headset.
- **Switching from a DSC mode (4/5) down to a low mode (0–3) can require a link box power-cycle.** After a DSC session the HMD's video bridge latches in DSC operation; low modes then stay black and no software-side fix is known (SteamVR restarts do not help, and HTC's own runtime cannot clear it either). A link box power-cycle restores all modes. Switching low → DSC is unaffected.
- SteamVR Home can be significantly more demanding at 4896x2448 than at 2448x1224.
- Vive Console and HTC OpenXR utilities require the HTC runtime service to be restored.
- The SRanipal package contains Vive Pro Eye APIs, but eye tracking and foveated rendering are not integrated into this OpenVR driver.

## Restore HTC's driver and VIVE Console

If you installed with `Setup.exe`, simply uninstall it: it stops SteamVR, restores HTC's `viveVR` registration, and re-enables the service for you. For source installs, close SteamVR, then run from the repository:

```powershell
powershell -ExecutionPolicy Bypass -File dist/vive-runtime.ps1 -Enable
powershell -ExecutionPolicy Bypass -File dist/install.ps1 -Restore
```

Run the first command from **Administrator PowerShell**. It restores `VIVE Runtime Service` to Automatic startup. The second command registers HTC's `viveVR` driver again. Start VIVE Console and allow its normal startup sequence to complete before using SteamVR with HTC's driver.
