// Monado credits (BSL-1.0, full text in LICENSES/BSL-1.0.txt):
// - LUT texel grid convention (u = gx/(N-1), v = gy/(N-1)) matches Monado render_distortion.c:
//   Copyright 2019-2026, Collabora, Ltd.
// - Per-device rolling scanout span reference: Monado vive_common.c vive_variant_scanout_info:
//   Copyright 2020-2021, Collabora, Ltd. and Copyright 2025, Beyley Cardellio.
//   Mode scanout durations here were independently measured from VP2 EDIDs (2026-12-23).

use std::{
	ffi::{c_char, c_void, CStr},
	path::PathBuf,
	ptr::null_mut,
	sync::{
		atomic::{AtomicBool, Ordering},
		Arc, LazyLock, Mutex, OnceLock,
	},
	time::Instant,
};

use cppvtbl::VtableRef;
use lens_distortion::{Eye, HtcLens, LensClient};
use libloading::Library;
use tracing::{error, info, warn};
use vive_hid::Mode;

use crate::{
	driver_context::get_interface,
	openvr::{
		IVRServerDriverHost, IVRServerDriverHostVtable, IVRServerDriverHost_Version,
		TrackedDevicePose_t,
	},
	setting,
	settings::Setting,
};

const LVR009_LENS: Setting<bool> = setting!("vivepro2", "liquidvr009Lens");
const AUTO_BRIGHTNESS: Setting<bool> = setting!("vivepro2", "autoBrightness");
const REAL_VSYNC: Setting<bool> = setting!("vivepro2", "liquidvr009RealVsync");
const ATW_PARAM: Setting<f32> = setting!("vivepro2", "liquidvr009Atw");
const HP_DEVICE: Setting<bool> = setting!("vivepro2", "liquidvr009HpDevice");
const HTC_VSYNC: Setting<bool> = setting!("vivepro2", "liquidvr009HtcVsync");
const PIPELINE_V2: Setting<bool> = setting!("vivepro2", "liquidvr009PipelineV2");
const V2_HORIZON_OFFSET_MS: Setting<f32> = setting!("vivepro2", "liquidvr009HorizonOffsetMs");
const V2_PHOTONS_TO_VBLANK: Setting<f32> = setting!("vivepro2", "photonsToVblank");
const V2_DRAW_PHASE_MS: Setting<f32> = setting!("vivepro2", "liquidvr009V2PhaseMs");
const ATW_SCANOUT_SPAN_MS: Setting<f32> = setting!("vivepro2", "liquidvr009AtwScanoutMs");
const SYNC_TIMEOUT_MS: Setting<f32> = setting!("vivepro2", "liquidvr009SyncTimeoutMs");
const APP_PACING: Setting<bool> = setting!("vivepro2", "liquidvr009AppPacing");
type VsyncCallback = extern "C" fn(f64);
type Lvr009SetVsyncCbFn = unsafe extern "C" fn(VsyncCallback);

static VSYNC_HOST: OnceLock<&'static VtableRef<IVRServerDriverHostVtable>> = OnceLock::new();
static VSYNC_LOGGED: AtomicBool = AtomicBool::new(false);

extern "C" fn on_lvr_vsync(offset_seconds: f64) {
	if VSYNC_HOST.get().is_none() {
		if let Ok(host) = get_interface::<IVRServerDriverHostVtable>(IVRServerDriverHost_Version) {
			let _ = VSYNC_HOST.set(host);
		}
	}
	if let Some(host) = VSYNC_HOST.get() {
		host.VsyncEvent(offset_seconds);
		if !VSYNC_LOGGED.swap(true, Ordering::Relaxed) {
			info!("lvr009 real VsyncEvent callback active (IVRServerDriverHost::VsyncEvent)");
		}
	}
}
type PoseCallback = extern "C" fn(f32, *mut f32, *mut f32) -> i32;
type Lvr009SetPoseCbFn = unsafe extern "C" fn(PoseCallback);
type Lvr009SetAtwParamFn = unsafe extern "C" fn(f32);
type Lvr009SetHpDeviceFn = unsafe extern "C" fn(i32);
type Lvr009SetHtcVsyncFn = unsafe extern "C" fn(i32);
type Lvr009SetPipelineV2Fn = unsafe extern "C" fn(i32);
type Lvr009SetPhotonTimingFn = unsafe extern "C" fn(f32, f32);
type Lvr009SetV2DrawPhaseMsFn = unsafe extern "C" fn(f32);
type Lvr009SetAtwScanoutSpanMsFn = unsafe extern "C" fn(f32);
type Lvr009SetSyncTimeoutMsFn = unsafe extern "C" fn(f32);
type Lvr009SetAppPacingFn = unsafe extern "C" fn(i32);

static POSE_HOST: OnceLock<&'static VtableRef<IVRServerDriverHostVtable>> = OnceLock::new();

extern "C" fn on_lvr_pose(pred_sec: f32, out_mat: *mut f32, out_meta: *mut f32) -> i32 {
	if out_mat.is_null() || out_meta.is_null() {
		return 0;
	}
	if POSE_HOST.get().is_none() {
		if let Ok(host) = get_interface::<IVRServerDriverHostVtable>(IVRServerDriverHost_Version) {
			let _ = POSE_HOST.set(host);
		}
	}
	if let Some(host) = POSE_HOST.get() {
		let mut poses: [TrackedDevicePose_t; 1] = unsafe { std::mem::zeroed() };
		host.GetRawTrackedDevicePoses(pred_sec, poses.as_mut_ptr(), 1);
		let p = &poses[0];
		unsafe {
			std::ptr::copy_nonoverlapping(
				&p.mDeviceToAbsoluteTracking as *const _ as *const f32,
				out_mat,
				12,
			);
			let m_out = std::slice::from_raw_parts_mut(out_meta, 6);
			m_out[0] = p.vAngularVelocity.v[0];
			m_out[1] = p.vAngularVelocity.v[1];
			m_out[2] = p.vAngularVelocity.v[2];
			m_out[3] = p.vVelocity.v[0];
			m_out[4] = p.vVelocity.v[1];
			m_out[5] = p.vVelocity.v[2];
		}
		if p.bPoseIsValid {
			1
		} else {
			0
		}
	} else {
		0
	}
}

type LumCallback = extern "C" fn(f32, f32);
type Lvr009SetLumCbFn = unsafe extern "C" fn(LumCallback);

static LATEST_LUM: LazyLock<Mutex<Option<(Instant, f32, f32)>>> =
	LazyLock::new(|| Mutex::new(None));

extern "C" fn on_luminance(mean_lum: f32, bright_frac: f32) {
	if let Ok(mut guard) = LATEST_LUM.lock() {
		*guard = Some((Instant::now(), mean_lum, bright_frac));
	}
}

pub fn latest_luminance() -> Option<(Instant, f32, f32)> {
	LATEST_LUM.lock().ok().and_then(|guard| *guard)
}
const LUT_SIZE: u32 = 128;

type Lvr009CreateFn = unsafe extern "C" fn(
	*const f32,
	*const f32,
	u32,
	i32,
	u32,
	u32,
	extern "C" fn(i32, *const c_char),
) -> *mut c_void;

extern "C" fn lvr009_log_cb(level: i32, msg: *const c_char) {
	if msg.is_null() {
		return;
	}
	let text = unsafe { CStr::from_ptr(msg) }.to_string_lossy();
	if level >= 2 {
		warn!("{text}");
	} else {
		info!("{text}");
	}
}

#[link(name = "kernel32")]
unsafe extern "system" {
	fn GetModuleHandleExW(flags: u32, module_name: *const u16, out_module: *mut *mut c_void)
		-> i32;
	fn GetModuleFileNameW(module: *mut c_void, filename: *mut u16, size: u32) -> u32;
}

fn sibling_dll_path(name: &str) -> Result<PathBuf, String> {
	unsafe {
		let mut module = null_mut();
		let addr = lvr009_log_cb as *const () as *const u16;
		if GetModuleHandleExW(0x4 | 0x2, addr, &mut module) == 0 || module.is_null() {
			return Err("GetModuleHandleExW(FROM_ADDRESS) failed".to_string());
		}
		let mut buf = vec![0u16; 1024];
		let len = GetModuleFileNameW(module, buf.as_mut_ptr(), buf.len() as u32);
		if len == 0 {
			return Err("GetModuleFileNameW failed".to_string());
		}
		buf.truncate(len as usize);
		let path = PathBuf::from(String::from_utf16_lossy(&buf));
		let dir = path
			.parent()
			.ok_or_else(|| "driver DLL path has no parent directory".to_string())?;
		Ok(dir.join(name))
	}
}

fn identity_lut(size: u32) -> Vec<f32> {
	let mut out = Vec::with_capacity((size * size * 6) as usize);
	for gy in 0..size {
		for gx in 0..size {
			let u = gx as f32 / (size - 1) as f32;
			let v_topdown = gy as f32 / (size - 1) as f32;
			for _ in 0..3 {
				out.push(u);
				out.push(v_topdown);
			}
		}
	}
	out
}

fn build_lut(lens: Option<&HtcLens>, eye: Eye, inverse: bool) -> Vec<f32> {
	let Some(lens) = lens else {
		return identity_lut(LUT_SIZE);
	};
	let mut out = Vec::with_capacity((LUT_SIZE * LUT_SIZE * 6) as usize);
	for gy in 0..LUT_SIZE {
		for gx in 0..LUT_SIZE {
			let u_out = gx as f32 / (LUT_SIZE - 1) as f32;
			let v_topdown = gy as f32 / (LUT_SIZE - 1) as f32;
			let f_v = 1.0 - v_topdown;
			let input_v = if inverse { 1.0 - f_v } else { f_v };
			match lens.distort(eye, [u_out, input_v]) {
				Ok(res) => {
					out.push(res.red[0]);
					out.push(1.0 - res.red[1]);
					out.push(res.green[0]);
					out.push(1.0 - res.green[1]);
					out.push(res.blue[0]);
					out.push(1.0 - res.blue[1]);
				}
				Err(err) => {
					warn!("lvr009 lens distort failed, using identity LUT: {err}");
					return identity_lut(LUT_SIZE);
				}
			}
		}
	}
	out
}

pub fn create_ptr(lens: Option<Arc<HtcLens>>, lens_inverse: bool, mode: Mode) -> *mut c_void {
	let amd_probe = unsafe { Library::new("amdlvr64.dll") };
	match amd_probe {
		Ok(lib) => {
			// Keep the AMD runtime loaded for the session, matching lvr009's own LoadLibraryA lifetime.
			std::mem::forget(lib);
		}
		Err(err) => {
			error!("liquidvr009 requires AMD LiquidVR runtime amdlvr64.dll, which failed to load ({err}); falling back to native DirectMode");
			return null_mut();
		}
	}
	let dll_path = match sibling_dll_path("lvr009.dll") {
		Ok(p) => p,
		Err(err) => {
			error!("lvr009 cannot locate lvr009.dll next to driver: {err}");
			return null_mut();
		}
	};
	let lens_enabled = LVR009_LENS.get() && lens.is_some();
	let lut_l = build_lut(lens.as_deref(), Eye::Left, lens_inverse);
	let lut_r = build_lut(lens.as_deref(), Eye::Right, lens_inverse);

	unsafe {
		let lib = match Library::new(&dll_path) {
			Ok(lib) => lib,
			Err(err) => {
				error!("lvr009 failed to load {}: {err}", dll_path.display());
				return null_mut();
			}
		};
		let create: Lvr009CreateFn = match lib.get::<Lvr009CreateFn>(b"lvr009_create") {
			Ok(sym) => *sym,
			Err(err) => {
				error!("lvr009 missing export lvr009_create: {err}");
				return null_mut();
			}
		};
		let hp_device = HP_DEVICE.get();
		if let Ok(set_hp) = lib.get::<Lvr009SetHpDeviceFn>(b"lvr009_set_hp_device") {
			set_hp(hp_device as i32);
			info!("lvr009 liquidvr009HpDevice={hp_device} passed to lvr009 before create");
		} else if hp_device {
			warn!("lvr009 missing optional export lvr009_set_hp_device; HP3D toggle ignored");
		}
		let htc_vsync = HTC_VSYNC.get();
		if let Ok(set_hv) = lib.get::<Lvr009SetHtcVsyncFn>(b"lvr009_set_htc_vsync") {
			set_hv(htc_vsync as i32);
			info!("lvr009 liquidvr009HtcVsync={htc_vsync} passed to lvr009 before create");
		} else if htc_vsync {
			warn!("lvr009 missing optional export lvr009_set_htc_vsync; HTC vsync toggle ignored");
		}
		let pipeline_v2 = PIPELINE_V2.get();
		if let Ok(set_v2) = lib.get::<Lvr009SetPipelineV2Fn>(b"lvr009_set_pipeline_v2") {
			set_v2(pipeline_v2 as i32);
			info!("lvr009 liquidvr009PipelineV2={pipeline_v2} passed to lvr009 before create");
		} else if pipeline_v2 {
			warn!(
				"lvr009 missing optional export lvr009_set_pipeline_v2; pipelineV2 toggle ignored"
			);
		}
		// V2 horizon is independent of HMD prop 2001 (vivepro2.vsyncToPhotons):
		// 2001 drives SteamVR's timing, while this offsets the lvr009 pose target
		// relative to the photon latch. Default 0.4 ms preserves prior behavior.
		let raw_horizon_ms = V2_HORIZON_OFFSET_MS.get_or(0.4);
		let horizon_ms = if raw_horizon_ms.is_finite() {
			raw_horizon_ms.clamp(-5.0, 20.0)
		} else {
			0.4
		};
		let v2p = horizon_ms * 0.001;
		let raw_p2v = V2_PHOTONS_TO_VBLANK.get();
		let p2v = if raw_p2v >= 0.0 { raw_p2v } else { 0.007924 };
		if let Ok(set_pt) = lib.get::<Lvr009SetPhotonTimingFn>(b"lvr009_set_photon_timing") {
			set_pt(v2p, p2v);
			info!(
				"lvr009 V2 horizon offset passed horizonOffsetMs={horizon_ms:.3} (vivepro2.vsyncToPhotons stays independent for prop 2001) photonsToVblank={p2v:.6}"
			);
		}
		let raw_phase = V2_DRAW_PHASE_MS.get();
		let phase_ms = if raw_phase > 0.0 { raw_phase } else { 3.5 };
		if let Ok(set_ph) = lib.get::<Lvr009SetV2DrawPhaseMsFn>(b"lvr009_set_v2_draw_phase_ms") {
			set_ph(phase_ms);
			info!("lvr009 liquidvr009V2PhaseMs={phase_ms} passed to lvr009");
		}
		let raw_scan_ms = ATW_SCANOUT_SPAN_MS.get_or(-1.0);
		let scan_ms =
			super::scanout_setting::resolve_atw_scanout_span_ms(raw_scan_ms, mode.scanout_time_s);
		info!(
			"lvr009 liquidvr009AtwScanoutMs raw={raw_scan_ms} resolved={scan_ms} ms for mode {} (EDID scanout {:.6} ms)",
			mode.id,
			mode.scanout_time_s * 1000.0
		);
		if let Ok(set_as) =
			lib.get::<Lvr009SetAtwScanoutSpanMsFn>(b"lvr009_set_atw_scanout_span_ms")
		{
			set_as(scan_ms);
			info!("lvr009 liquidvr009AtwScanoutMs={scan_ms} passed to lvr009");
		} else if scan_ms != 0.0 {
			warn!("lvr009 missing optional export lvr009_set_atw_scanout_span_ms; rolling scanout ATW ignored");
		}
		let raw_sync_ms = SYNC_TIMEOUT_MS.get_or(1.0);
		let sync_ms = if raw_sync_ms.is_finite() {
			raw_sync_ms.clamp(0.0, 20.0)
		} else {
			1.0
		};
		if let Ok(set_sync) = lib.get::<Lvr009SetSyncTimeoutMsFn>(b"lvr009_set_sync_timeout_ms") {
			set_sync(sync_ms);
			info!("lvr009 liquidvr009SyncTimeoutMs={sync_ms} passed to lvr009");
		} else {
			warn!("lvr009 missing optional export lvr009_set_sync_timeout_ms; V2 sync acquire keeps previous timeout");
		}
		let app_pacing = APP_PACING.get_or(true);
		if let Ok(set_pace) = lib.get::<Lvr009SetAppPacingFn>(b"lvr009_set_app_pacing") {
			set_pace(app_pacing as i32);
			info!("lvr009 liquidvr009AppPacing={app_pacing} passed to lvr009");
		} else if app_pacing {
			warn!("lvr009 missing optional export lvr009_set_app_pacing; V2 PostPresent remains non-blocking");
		}
		if AUTO_BRIGHTNESS.get() {
			if let Ok(set_lum_cb) = lib.get::<Lvr009SetLumCbFn>(b"lvr009_set_luminance_callback") {
				set_lum_cb(on_luminance as LumCallback);
			} else {
				warn!("lvr009 missing optional export lvr009_set_luminance_callback; auto-brightness luminance disabled");
			}
		} else {
			info!("lvr009 autoBrightness=false: luminance pass disabled for clean presentation baseline");
		}
		let comp = create(
			lut_l.as_ptr(),
			lut_r.as_ptr(),
			LUT_SIZE,
			lens_enabled as i32,
			mode.width,
			mode.height,
			lvr009_log_cb,
		);
		let atw_val = ATW_PARAM.get();
		if atw_val != 0.0 {
			if let Ok(set_pose_cb) = lib.get::<Lvr009SetPoseCbFn>(b"lvr009_set_pose_callback") {
				set_pose_cb(on_lvr_pose as PoseCallback);
			} else {
				warn!("lvr009 missing optional export lvr009_set_pose_callback; ATW disabled");
			}
			if let Ok(set_atw) = lib.get::<Lvr009SetAtwParamFn>(b"lvr009_set_atw_param") {
				set_atw(atw_val);
			} else {
				warn!("lvr009 missing optional export lvr009_set_atw_param; ATW disabled");
			}
			info!("lvr009 liquidvr009Atw={atw_val}: pose callback and ATW param registered");
		} else {
			info!("lvr009 liquidvr009Atw=0 (off)");
		}
		if REAL_VSYNC.get() {
			if let Ok(set_vsync_cb) = lib.get::<Lvr009SetVsyncCbFn>(b"lvr009_set_vsync_callback") {
				set_vsync_cb(on_lvr_vsync as VsyncCallback);
				info!("lvr009 liquidvr009RealVsync=true: vsync callback registered with lvr009");
			} else {
				warn!(
					"lvr009 liquidvr009RealVsync=true but lvr009_set_vsync_callback export missing"
				);
			}
		} else {
			info!("lvr009 liquidvr009RealVsync=false: legacy vrserver auto vsync (2043 unset)");
		}
		std::mem::forget(lib);
		info!(
			"lvr009 loaded C++ lvr009.dll from {} component={comp:p} lens_pass={lens_enabled}",
			dll_path.display()
		);
		comp
	}
}

#[cfg(test)]
mod tests {
	use super::*;

	#[test]
	fn luminance_callback_records_latest_sample() {
		on_luminance(0.42, 0.15);
		let (ts, mean_lum, bright_frac) = latest_luminance().expect("sample stored");
		assert!(ts.elapsed().as_secs() < 5);
		assert!((mean_lum - 0.42).abs() < 1e-6);
		assert!((bright_frac - 0.15).abs() < 1e-6);
	}

	#[test]
	fn identity_lut_is_unit_square_and_row_major() {
		let lut = identity_lut(4);
		assert_eq!(lut.len(), 4 * 4 * 6);
		assert_eq!(&lut[0..6], &[0.0, 0.0, 0.0, 0.0, 0.0, 0.0]);
		assert_eq!(&lut[lut.len() - 6..], &[1.0, 1.0, 1.0, 1.0, 1.0, 1.0]);
	}
}
