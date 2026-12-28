# Vive Pro 2 linux driver
/driver_viveVR.so
## Why

Because HTC doesn't care about non-windows users, even if OG Vive worked just fine for them

## How

SteamVR common headset driver `driver_lighthouse`, which is used for OG Vive, tracks Vive Pro 2, but expects `viveVR` driver to provide its display. This driver is a replacement for `viveVR`, it provides display (resolution, lens distortion) for the SteamVR compositor, and configures the headset itself

## Progress

### Working

- HMD image - standard interface (DP) used, however there are some things missing in kernel, see patches below
- Audio output - standard interface used
- Front facing camera - works, with minor noise/distortion, standard interface (UVC) used
- Lighthouse power management
- Headset, controllers, Vive tracker (tracking) - part of original driver
- Headset/controllers firmware updates - part of original driver

### TODO

- Configuration utilities - most of reconfiguration (resolution, noise cancelation, brightness, lighthouse power management) abilities are already reverse-engineered, they just aren't easly configurable, some GUI utility should be written
- Driver-drawn IPD overlay helper - not implemented (the `run_ipd_overlay` stub in `hmd.rs` is commented out). The headset's IPD *is* read live and mirrored into SteamVR, though (see Configuration), so SteamVR's built-in IPD UI serves as the visual helper.
- Audio output is not targeted to correct device yet (You need to manually switch it every time), it should be possible to implement this feature in this driver however
- Front facing camera noise - can be solved with some kernel tinkering (UVC driver)
- Front facing camera distortion - distortion matrix should be submitted to SteamVR
- Standalone driver/integration with OpenHMD/Monado - most complex parts (tracking) is already implemented in open source, only thing needed - is to port vive pro 2 specific features/tools
- Vive Wireless Adapter - support may be implemented, i have some ideas about how it should work, however i dont have one for testing, see donate section below, first received donations will be spent on one

### Will not work

- Vive Console software (GUI utilities etc) - this driver own utilities should be used instead


## Installation

This driver can be built using [nix package manager](https://nixos.org/download.html) (it works on any distribution), build is fully reproducible, all needed dependencies will be downloaded automatically:

```sh
# Note: the #driver-vivevr-release part of this command is not a comment, it's just github syntax highlighter is wrong
nix build --extra-experimental-features nix-command --extra-experimental-features flakes .#driver-vivevr-release
```

...or using manual building instructions from here (i dont provide any guarantees about contents of this repo) https://github.com/santeri3700/vive-pro-2-on-linux#install-vive-pro-2-linux-driver-by-certainlach

...or be downloaded from patreon page, see donate section below

And then installed via

```sh
./install.sh
```

Driver is registered using SteamVR `vrpathreg`, VIVE Console is not required to be installed (installer unregisters its `viveVR` driver, if it is installed)

The only modified SteamVR file is room setup `sharedassets0.assets` (backed up as `sharedassets0.assets.bak`): two of its textures declare more mip levels than their size allows, which crashes room setup with Mesa built with assertions enabled

If older version of this driver (which replaced `driver_lighthouse.so`) was installed, restore SteamVR installation first: Manage => Installed Files => Verify integrity in tool files

### Windows (experimental)

The replacement can be built and used on Windows with SteamVR's lighthouse tracking and DirectMode 009 support. VIVE Console is not required during normal use.

See [WINDOWS.md](WINDOWS.md) for the prebuilt installer, build-from-source instructions, the driver switcher, HTC runtime isolation, recommended settings, display modes, limitations, and restoration.

## Configuration

Resolution and refresh rate can be changed in SteamVR Settings => Vive Pro 2. Restart SteamVR after changing the display mode.

In `steamvr.vrsettings`:

`vivepro2.resolution`: `0-5`, 0 by default, to make it most compatible with every hardware

Reconfigures helmet to specified resolution/framerate before startup

- 0 - 2448x1224 90fps
- 1 - 2448x1224 120fps
- 2 - 3264x1632 90fps
- 3 - 3680x1836 90fps
- 4 - 4896x2448 90fps
- 5 - 4896x2448 120fps

Similar to original vive console utility

Display brightness is adjusted live with the SteamVR brightness slider, which writes the `steamvr.analogGain` setting; the driver mirrors it onto the panel. Values outside 0.0–1.0 are normalized at startup, so the UI maximum remains 100%. Matching HTC's manual control, 0–100% maps to raw panel values 80–130 (80% → 120, 100% → 130). There is no `vivepro2.brightness` key.

`vivepro2.noiseCancel`: `true/false`, disabled by default

Toggle built-in microphone noise canceling

Similar option exists in vive console

Audio controls are available in the Vive Pro 2 SteamVR menu: `vivepro2.volume` (0–100, default 80), `vivepro2.micMuted`, `vivepro2.volumeLimit` (enabled by default), `vivepro2.volumeLimitPercent` (default 80), and `vivepro2.soundBoost`. Hardware volume and mute buttons update the corresponding settings. Windows uses the Vive Pro 2 WASAPI render/capture endpoints; Linux uses the headset ALSA mixer. Sound Boost is a separate high-impedance headphone output setting, not part of the volume limiter.

`vivepro2.lensBackend`: `"htc"` (default) or `"dll"`

Selects how the custom display computes lens projection and distortion. `"htc"` uses the built-in pure-Rust lens model computed directly from the headset's factory `inhouse_lens_correction` calibration — no `LibLensDistortion.dll`, OpenCV, or `champagne` needed. `"dll"` uses HTC's `LibLensDistortion.dll` as before. If the built-in model fails to parse the calibration (e.g. an unsupported `model_type`), it falls back to `"dll"` with a warning in `vrserver.txt`. Restart SteamVR after changing it.

`vivepro2.directModeBackend`: `"steamvr"` (default) or `"liquidvr009"`

Selects the `IVRDriverDirectModeComponent_009` component returned by the HMD driver on Windows. `"steamvr"` passes SteamVR's native DirectMode 009 component straight through unchanged (no wrapper). `"liquidvr009"` returns the self-owned C++ presenter from `lvr009.dll` (AMD GPU only, uses AMD LiquidVR `amdlvr64.dll`), which composites submitted layers, applies the HtcLens distortion LUT pass and whole-image 6DOF ATW, and drives panel vsync itself. Related `vivepro2` settings: `liquidvr009Lens` (default `true`), `liquidvr009RealVsync` (default `true`, sends SteamVR `VsyncEvent`), `autoBrightness` (default `true`), and `liquidvr009Atw` (default `1.0` full-strength 6DOF ATW, `0.0` disables ATW). If `amdlvr64.dll` is unavailable (e.g. an NVIDIA GPU) or `lvr009.dll` fails to load, `liquidvr009` logs the reason and falls back to native pass-through. Restart SteamVR after changing it.

IPD is handled live: the driver polls the headset's IPD sensor and writes `Prop_UserIpdMeters_Float` (filtered by `IpdFilter`: 0.5 mm hysteresis to start turning, then reports each change until 20 unchanged polls settle) and also pushes matching left/right eye-to-head matrices via `IVRServerDriverHost::SetDisplayEyeToHead` (x = ∓0.5 × (ipd + `steamvr.ipdOffset`), z from prop `2026`). Pushing matrices directly is required because the underlying lighthouse tracking driver also calls `SetDisplayEyeToHead` once, which sets SteamVR `vrserver`'s eye-to-head override flag and prevents `vrserver` from recomputing matrices from `Prop_UserIpdMeters_Float` on its own. With this push both the HUD IPD value and live eye-to-head spacing (`GetEyeToHeadTransform`) follow the knob without a restart (verified 2026-12-24 with a live `GetEyeToHeadTransform` probe during knob turns). The driver does not draw its own IPD overlay.

## Required kernel patches

- Mark HMD as non-display (Otherwise SteamVR will not be able to occupy display) https://lore.kernel.org/linux-kernel/20220118170037.14584-1-iam@lach.pw/ - should be fixed in kernel 5.18 with another patch

- Support type VII timings in DisplayID (VIVE reports mode in them) https://lore.kernel.org/linux-kernel/20220118215956.17229-1-iam@lach.pw/ - merged to kernel in 5.18

- Support fixed DSC BPP rate https://lore.kernel.org/linux-kernel/20220220151940.58327-1-iam@lach.pw/, https://lore.kernel.org/linux-kernel/20220220151940.58327-2-iam@lach.pw/ - not yet merged, currently planning to propose it to 5.19, without this patch highest resolution modes will not work

All of those patches are kept up-to-date in this repo, in `kernel-patches` subdirectory

I recommend you to use kernel 5.17+, as there is other issues in older kernels

If you use NixOS, then you can use kernelPatches from this flake:
```nix
boot.kernelPatches = vivepro2-linux-driver.kernelPatches;
```

If you use arch btw, then you can use this kernel package with all required patches applied (i have not tested it, and can't provide any guarantees about contents of this repo): https://github.com/santeri3700/vive-pro-2-on-linux

I don't recommend using other distributions, because it will be harder, because of usage of bleeding-edge kernel, but it should work, and I will fix any issues with them (I.e I have fixed usage of this driver on ubuntu)

## Donate

I dont have enough motivation making this thing work for everyone/adding features everyone wants/needs

You can, however, help me to develop this motivation, here: https://patreon.com/0lach

# Third-party code and license notices

This project is licensed under GPL-2.0 (see `LICENSE`), with portions derived from **Monado** retaining their **Boost Software License 1.0 (BSL-1.0)** license (BSL-1.0 is a permissive, GPL-compatible license). Full BSL-1.0 license text is included in `LICENSES/BSL-1.0.txt`. Upstream project: https://gitlab.freedesktop.org/monado/monado

| Where Monado is used in this tree | Monado source files | Monado copyright notices (from upstream files) | How used |
|---|---|---|---|
| `crates/lens-distortion/src/htc.rs` (`HtcLens` lens model math, models, JSON/version/intrinsics parsing) | `src/xrt/auxiliary/htc/htc_config.cpp`, `src/xrt/auxiliary/htc/htc_config.h` | `Copyright 2025-2026, Beyley Cardellio` | Equations and config parsing adapted, then corrected and verified directly against HTC's `LibLensDistortion.dll` (`distortUV`, `getGrowForUndistort`, `getIntrinsic`); Monado-derived portions stay under BSL-1.0. |
| `native/vsync-core/atw_scanout.hpp`, `native/lvr009/lvr009.cpp` (`AtwUv` / `PSLensAtw` and V2 worker begin/end scanout pose horizons), and scanout ratio default reference | `src/xrt/auxiliary/render/shaders/distortion.comp`, `src/xrt/compositor/main/comp_renderer.c`, `src/xrt/auxiliary/vive/vive_common.c` | `Copyright 2021-2022, Collabora Ltd.`; `Copyright 2019-2026, Collabora, Ltd.`; `Copyright 2024-2026, NVIDIA CORPORATION.`; `Copyright 2020-2021, Collabora, Ltd.`; `Copyright 2025, Beyley Cardellio` | Per-row rolling-scanout ATW idea and `(1-s)*M_begin*v + s*M_end*v` homogeneous blend (`fb023f6`), begin/end pose horizons at display start + scanout span, and `2448/2574` VP2 scanout ratio reference (`vive_common.c`). Also unit-tested in `native/vsync-core/test_timing_core.cpp`. |
| `native/vsync-core/lens_lut.hpp`, `native/lvr009/lvr009.cpp` (`LutUv` used by `PSLens` and `PSLensAtw`), and `bin/driver-vivevr/src/driver/self_009_liquidvr.rs` LUT grid convention (`u = gx/(N-1)`) | `src/xrt/auxiliary/render/shaders/distortion.comp` (`position_to_uv` `STRETCH`/`OFFSET`), `src/xrt/auxiliary/render/render_distortion.c` (LUT grid layout, `RENDER_DISTORTION_IMAGE_DIMENSIONS = 128`) | `Copyright 2021-2022, Collabora Ltd.` (author Jakob Bornecrantz); `Copyright 2019-2026, Collabora, Ltd.` (author Jakob Bornecrantz) | Exact bilinear LUT texel-center stretch/offset mapping for a 128×128 LUT sampled at `i/(N-1)` grid nodes; LUT grid convention (`gx/(N-1)`). |

Monado was also **read as design reference only** (documented in `WINDOWS.md`, no code copied): `comp_compositor.c` layer commit/draw behavior (no frame generation on app frame drops), `render_util.c` orientation-only time-warp matrix reference, `m_predict.c` / `m_relation_history` pose extrapolation approach (constant velocity, no angular acceleration), and `u_pacing_app.c` app-period pacing (OpenXR session pacing not applicable to OpenVR apps from a driver). `self_009_liquidvr.rs` also references `vive_common.c` only for the rolling scanout ratio concept; per-mode `Mode.scanout_time_s` values in `crates/vive-hid/src/lib.rs` were independently measured from live VP2 EDIDs on 2026-12-23.

# Thanks

https://github.com/ChristophHaag for initial OpenVR guidance, which helped me to fix some issues

https://github.com/santeri3700 for writing driver/kernel build instructions here: https://github.com/santeri3700/vive-pro-2-on-linux (i don't provide any guarantees about contents of this repo)

Testers, backers, everyone else
