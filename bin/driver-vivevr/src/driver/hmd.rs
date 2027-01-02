use std::{
	ffi::{c_void, CStr},
	os::raw::c_char,
	rc::Rc,
	sync::{
		atomic::{AtomicBool, Ordering},
		Arc, Mutex, OnceLock,
	},
	thread,
	time::{Duration, Instant},
};

use crate::{
	driver::{
		hidden_mesh::{triangulate_visibility, visibility_boundary},
		hmd_audio::{HmdAudioKeys, HmdAudioSettings},
		hmd_input::HmdInput,
	},
	driver_context::get_interface,
	driver_host::{hook_tracked_device_added, real_tracked_device_added},
	setting,
	settings::{set_properties, Property, PropertyValue, Setting, PROPERTIES},
	Error, Result,
};
#[cfg(not(windows))]
use std::{env::var_os, ffi::OsString, process::Command};

use cppvtbl::{impl_vtables, HasVtable, VtableRef, WithVtables};
use lens_distortion::{Eye, HtcLens, LeftRightTopBottom, LensClient, LensLibrary, StubClient};
use openvr::{
	k_unBoolPropertyTag, k_unFloatPropertyTag, ETrackedDeviceProperty, ETrackedPropertyError,
	HmdMatrix34_t, HmdVector2_t, IVRProperties, PropertyContainerHandle_t, PropertyRead_t,
};
use tracing::{debug, error, info, warn};
use vive_hid::{Mode, SteamDevice, ViveDevice, MAX_BRIGHTNESS, MIN_BRIGHTNESS};

use crate::openvr::{
	DistortionCoordinates_t, DriverPose_t, ETrackedDeviceClass, EVREye, EVRInitError,
	ITrackedDeviceServerDriver, ITrackedDeviceServerDriverVtable, IVRDisplayComponent,
	IVRDisplayComponentVtable, IVRDisplayComponent_Version, IVRDriverDirectModeComponent_Version,
	IVRServerDriverHost, IVRServerDriverHostVtable, IVRServerDriverHost_Version,
};

const HMD_RESOLUTION: Setting<i32> = setting!("vivepro2", "resolution");
const NOISE_CANCEL: Setting<bool> = setting!("vivepro2", "noiseCancel");
const VISIBILITY_MESHES: Setting<bool> = setting!("vivepro2", "visibilityMeshes");
const VOLUME: Setting<i32> = setting!("vivepro2", "volume");
const MIC_MUTED: Setting<bool> = setting!("vivepro2", "micMuted");
const VOLUME_LIMIT: Setting<bool> = setting!("vivepro2", "volumeLimit");
const VOLUME_LIMIT_PERCENT: Setting<i32> = setting!("vivepro2", "volumeLimitPercent");
const SOUND_BOOST: Setting<bool> = setting!("vivepro2", "soundBoost");
const LENS_BACKEND: Setting<String> = setting!("vivepro2", "lensBackend");
const DIRECT_MODE_BACKEND: Setting<String> = setting!("vivepro2", "directModeBackend");
const LIQUIDVR009_REAL_VSYNC: Setting<bool> = setting!("vivepro2", "liquidvr009RealVsync");
const VSYNC_TO_PHOTONS: Setting<f32> = setting!("vivepro2", "vsyncToPhotons");
const PHOTONS_TO_VBLANK: Setting<f32> = setting!("vivepro2", "photonsToVblank");
const IPD_OFFSET: Setting<f32> = setting!("steamvr", "ipdOffset");
// SteamVR's built-in HMD brightness slider writes this global setting; the
// driver mirrors it onto the panel's setbrightness command in real time.
const ANALOG_GAIN: Setting<f32> = setting!("steamvr", "analogGain");
const AUTO_BRIGHTNESS: Setting<bool> = setting!("vivepro2", "autoBrightness");

const STATUS_TIMEOUT: Duration = Duration::from_secs(2);
const IPD_HYSTERESIS_MM: f32 = 0.5;
const IPD_RAW_PER_MM: f32 = 100.0;
// Status reports arrive at ~19 Hz (~53 ms median spacing); 20 unchanged polls settle a turn after ~1 s.
const IPD_SETTLE_POLLS: u8 = 20;

// Scene-luminance auto-brightness (dim-only above user's manual slider baseline, linear 0..1 luminance).
// Calibrated above measured SteamVR Home baseline (mean linear lum ~0.07, range 0.017-0.143 on 2026-12-24).
const AUTO_MEAN_LUM_START: f32 = 0.15;
const AUTO_MEAN_LUM_FULL: f32 = 0.40;
const AUTO_BRIGHT_FRAC_START: f32 = 0.08;
const AUTO_BRIGHT_FRAC_FULL: f32 = 0.35;
const AUTO_DIM_DEMAND_RATE: f32 = 0.8;
const AUTO_RESTORE_DEMAND_RATE: f32 = 0.5;
const AUTO_LUM_FRESH: Duration = Duration::from_millis(500);

fn auto_brightness_demand(mean_lum: f32, bright_frac: f32) -> f32 {
	if !mean_lum.is_finite() || !bright_frac.is_finite() {
		return 0.0;
	}
	let f_mean = ((mean_lum - AUTO_MEAN_LUM_START) / (AUTO_MEAN_LUM_FULL - AUTO_MEAN_LUM_START))
		.clamp(0.0, 1.0);
	let f_bright = ((bright_frac - AUTO_BRIGHT_FRAC_START)
		/ (AUTO_BRIGHT_FRAC_FULL - AUTO_BRIGHT_FRAC_START))
		.clamp(0.0, 1.0);
	f_mean.max(f_bright)
}

#[cfg(test)]
mod auto_brightness_tests {
	use super::auto_brightness_demand;

	#[test]
	fn below_thresholds_zero_and_above_full_one() {
		assert_eq!(auto_brightness_demand(0.14, 0.07), 0.0);
		assert_eq!(auto_brightness_demand(0.0, 0.0), 0.0);
		assert_eq!(auto_brightness_demand(0.40, 0.35), 1.0);
		assert_eq!(auto_brightness_demand(0.50, 0.60), 1.0);
		assert_eq!(auto_brightness_demand(f32::NAN, 0.5), 0.0);
	}

	#[test]
	fn monotonic_and_bright_fraction_path_triggers() {
		let half_mean = auto_brightness_demand(0.275, 0.0);
		assert!((half_mean - 0.5).abs() < 1e-5);
		let half_bright = auto_brightness_demand(0.0, 0.215);
		assert!((half_bright - 0.5).abs() < 1e-5);
		assert!(auto_brightness_demand(0.25, 0.10) > auto_brightness_demand(0.20, 0.10));
	}
}

fn map_eye(eye: EVREye) -> Eye {
	match eye {
		EVREye::Eye_Left => Eye::Left,
		EVREye::Eye_Right => Eye::Right,
	}
}

fn normalized_gain(gain: f32) -> f32 {
	if gain.is_finite() {
		gain.clamp(0.0, 1.0)
	} else {
		1.0
	}
}

/// HTC maps its 0–100% manual brightness setting to raw panel values 80–130.
fn brightness_from_gain(gain: f32) -> u8 {
	let range = (MAX_BRIGHTNESS - MIN_BRIGHTNESS) as f32;
	(MIN_BRIGHTNESS as f32 + normalized_gain(gain) * range).round() as u8
}

fn log_hmd_timing_properties(container: PropertyContainerHandle_t, stage: &str) {
	let mut f2001 = 0.0f32;
	let mut f2002 = 0.0f32;
	let mut f2042 = 0.0f32;
	let mut b2043 = false;
	let mut entries = [
		PropertyRead_t {
			prop: ETrackedDeviceProperty::Prop_SecondsFromVsyncToPhotons_Float,
			pvBuffer: (&mut f2001 as *mut f32).cast(),
			unBufferSize: std::mem::size_of::<f32>() as u32,
			unTag: k_unFloatPropertyTag,
			unRequiredBufferSize: 0,
			eError: ETrackedPropertyError::TrackedProp_Success,
		},
		PropertyRead_t {
			prop: ETrackedDeviceProperty::Prop_DisplayFrequency_Float,
			pvBuffer: (&mut f2002 as *mut f32).cast(),
			unBufferSize: std::mem::size_of::<f32>() as u32,
			unTag: k_unFloatPropertyTag,
			unRequiredBufferSize: 0,
			eError: ETrackedPropertyError::TrackedProp_Success,
		},
		PropertyRead_t {
			prop: ETrackedDeviceProperty::Prop_SecondsFromPhotonsToVblank_Float,
			pvBuffer: (&mut f2042 as *mut f32).cast(),
			unBufferSize: std::mem::size_of::<f32>() as u32,
			unTag: k_unFloatPropertyTag,
			unRequiredBufferSize: 0,
			eError: ETrackedPropertyError::TrackedProp_Success,
		},
		PropertyRead_t {
			prop: ETrackedDeviceProperty::Prop_DriverDirectModeSendsVsyncEvents_Bool,
			pvBuffer: (&mut b2043 as *mut bool).cast(),
			unBufferSize: std::mem::size_of::<bool>() as u32,
			unTag: k_unBoolPropertyTag,
			unRequiredBufferSize: 0,
			eError: ETrackedPropertyError::TrackedProp_Success,
		},
	];
	let batch_err =
		PROPERTIES.ReadPropertyBatch(container, entries.as_mut_ptr(), entries.len() as u32);
	if batch_err != ETrackedPropertyError::TrackedProp_Success {
		warn!("timing-props {stage}: ReadPropertyBatch failed: {batch_err:?}");
		return;
	}
	let fmt_prop = |i: usize, val: &str| -> String {
		if entries[i].eError == ETrackedPropertyError::TrackedProp_Success {
			format!("{}={}", prop_short_id(entries[i].prop), val)
		} else {
			format!(
				"{}=err({:?})",
				prop_short_id(entries[i].prop),
				entries[i].eError
			)
		}
	};
	info!(
		"timing-props {stage} container {container}: {}, {}, {}, {}",
		fmt_prop(0, &format!("{f2001:.6}")),
		fmt_prop(1, &format!("{f2002:.3}")),
		fmt_prop(2, &format!("{f2042:.6}")),
		fmt_prop(3, &format!("{b2043}")),
	);
}

fn prop_short_id(prop: ETrackedDeviceProperty) -> u32 {
	prop as u32
}

fn set_hmd_properties(container: PropertyContainerHandle_t, mode: Mode) {
	info!("setting display EDID D222:AA04");
	// Vive Pro 2 4896x2448 (modes 4 @90 and 5 @120) needs DSC to fit the panel
	// link. Exact params recovered from HTC ViveVRCompositor logs at BOTH refresh
	// rates - identical: "Set DSC parameter: version = 17, sliceCount = 8,
	// outputBpp = 128" (outputBpp 128 = 8.0 bpp x16, matching the EDID VESA DSC
	// block). vrcompositor reads props 2110/2111/2112 at mode-set and enables DSC
	// only when version!=0. sliceCount=8 is specific to 4896 width, so all other
	// modes get DSC off.
	let dsc_on = mode.width == 4896 && mode.height == 2448;
	let (dsc_version, dsc_slices, dsc_bppx16) = if dsc_on {
		(17i32, 8i32, 128i32)
	} else {
		(0i32, 0i32, 0i32)
	};
	let vsync_override = VSYNC_TO_PHOTONS.get();
	let vsync_to_photons = if vsync_override >= 0.0 {
		vsync_override
	} else {
		(1.0 / mode.frame_rate) + mode.extra_photon_vsync
	};
	let p2v_override = PHOTONS_TO_VBLANK.get();
	let p2v_value = if p2v_override >= 0.0 {
		Some(p2v_override)
	} else if p2v_override < -1.5 {
		None
	} else {
		Some(mode.scanout_time_s)
	};
	let p2v_label = p2v_value
		.map(|v| format!("{v:.6}"))
		.unwrap_or_else(|| "inherited (not written)".to_string());
	info!(
		"timing-props values applied: 2001={vsync_to_photons:.6} (vsyncToPhotons setting={vsync_override:.6}), 2042={p2v_label} (photonsToVblank setting={p2v_override:.6})"
	);
	let mut props = vec![
		Property::new(
			ETrackedDeviceProperty::Prop_DisplayFrequency_Float,
			PropertyValue::Float(mode.frame_rate),
		),
		Property::new(
			ETrackedDeviceProperty::Prop_DisplaySupportsMultipleFramerates_Bool,
			PropertyValue::Bool(false),
		),
		Property::new(
			ETrackedDeviceProperty::Prop_SecondsFromVsyncToPhotons_Float,
			PropertyValue::Float(vsync_to_photons),
		),
		// Property::new(
		// 	ETrackedDeviceProperty::Prop_MinimumIpdStepMeters_Float,
		// 	PropertyValue::Float(0.0005),
		// ),
		// Property::new(
		// 	ETrackedDeviceProperty::Prop_UserIpdMeters_Float,
		// 	// TODO
		// 	PropertyValue::Float(0.0005),
		// ),
		Property::new(
			ETrackedDeviceProperty::Prop_ContainsProximitySensor_Bool,
			PropertyValue::Bool(true),
		),
		// Only advertise the current mode's refresh rate. 90/120 is chosen by
		// the resolution mode (vivepro2.resolution), not by a runtime selector,
		// so a 90/120 dropdown would be a control that does nothing.
		Property::new(
			ETrackedDeviceProperty::Prop_DisplayAvailableFrameRates_Float_Array,
			PropertyValue::FloatArray(vec![mode.frame_rate]),
		),
		Property::new(
			ETrackedDeviceProperty::Prop_DisplaySupportsRuntimeFramerateChange_Bool,
			PropertyValue::Bool(false),
		),
		Property::new(
			ETrackedDeviceProperty::Prop_EdidVendorID_Int32,
			PropertyValue::Int32(0xD222),
		),
		Property::new(
			ETrackedDeviceProperty::Prop_EdidProductID_Int32,
			PropertyValue::Int32(0xAA04),
		),
		// DSC config (props 2110/2111/2112) that vrcompositor reads at mode-set.
		Property::new(
			ETrackedDeviceProperty::Prop_DSCVersion_Int32,
			PropertyValue::Int32(dsc_version),
		),
		Property::new(
			ETrackedDeviceProperty::Prop_DSCSliceCount_Int32,
			PropertyValue::Int32(dsc_slices),
		),
		Property::new(
			ETrackedDeviceProperty::Prop_DSCBPPx16_Int32,
			PropertyValue::Int32(dsc_bppx16),
		),
		// SteamVR's built-in HMD brightness slider (analog gain) - how the Index
		// and other HMDs expose brightness. The driver mirrors the slider value
		// (steamvr.analogGain) onto the panel's setbrightness command live.
		Property::new(
			ETrackedDeviceProperty::Prop_DisplaySupportsAnalogGain_Bool,
			PropertyValue::Bool(true),
		),
		Property::new(
			ETrackedDeviceProperty::Prop_DisplayMinAnalogGain_Float,
			PropertyValue::Float(0.0),
		),
		Property::new(
			ETrackedDeviceProperty::Prop_DisplayMaxAnalogGain_Float,
			PropertyValue::Float(1.0),
		),
	];
	if let Some(v) = p2v_value {
		props.push(Property::new(
			ETrackedDeviceProperty::Prop_SecondsFromPhotonsToVblank_Float,
			PropertyValue::Float(v),
		));
	}
	let (playback_id, recording_id) =
		crate::driver::hmd_audio::default_audio_device_ids();
	if let Some(id) = playback_id {
		info!("setting audio playback endpoint: {id}");
		props.push(Property::new(
			ETrackedDeviceProperty::Prop_Audio_DefaultPlaybackDeviceId_String,
			PropertyValue::string(&id),
		));
	}
	if let Some(id) = recording_id {
		info!("setting audio recording endpoint: {id}");
		props.push(Property::new(
			ETrackedDeviceProperty::Prop_Audio_DefaultRecordingDeviceId_String,
			PropertyValue::string(&id),
		));
	}
	if DIRECT_MODE_BACKEND
		.get()
		.eq_ignore_ascii_case("liquidvr009")
	{
		props.push(Property::new(
			ETrackedDeviceProperty::Prop_HasDriverDirectModeComponent_Bool,
			PropertyValue::Bool(true),
		));
		if LIQUIDVR009_REAL_VSYNC.get() {
			props.push(Property::new(
				ETrackedDeviceProperty::Prop_DriverDirectModeSendsVsyncEvents_Bool,
				PropertyValue::Bool(true),
			));
		}
	}
	set_properties(container, props);
}

#[impl_vtables(IVRDisplayComponent)]
struct HmdDisplay {
	lens: Rc<dyn LensClient>,
	mode: Mode,
	projections: [LeftRightTopBottom; 2],
	inverse: bool,
}

#[cfg(windows)]
type ComputeDistortionCpp = unsafe extern "C" fn(
	&VtableRef<IVRDisplayComponentVtable>,
	*mut DistortionCoordinates_t,
	EVREye,
	f32,
	f32,
) -> *mut DistortionCoordinates_t;

#[cfg(windows)]
unsafe extern "C" fn compute_distortion_cpp(
	this: &VtableRef<IVRDisplayComponentVtable>,
	pResult: *mut DistortionCoordinates_t,
	eEye: EVREye,
	fU: f32,
	fV: f32,
) -> *mut DistortionCoordinates_t {
	let top = unsafe { &*(this as *const _ as *const WithVtables<HmdDisplay>) };
	let result = IVRDisplayComponent::ComputeDistortion(&**top, eEye, fU, fV);
	unsafe { pResult.write(result) };
	pResult
}

fn make_hmd_display(lens: Rc<dyn LensClient>, mode: Mode) -> WithVtables<HmdDisplay> {
	let projections = [Eye::Left, Eye::Right].map(|eye| {
		lens.project(eye).unwrap_or_else(|err| {
			error!("failed to query lens projection: {err}");
			StubClient
				.project(eye)
				.expect("stub projection never fails")
		})
	});
	let inverse = projections[0].top > projections[0].bottom;
	WithVtables::new(HmdDisplay {
		lens,
		mode,
		projections,
		inverse,
	})
}

#[cfg(not(windows))]
fn create_display(lens: Rc<dyn LensClient>, mode: Mode) -> *mut c_void {
	let display = Box::leak(Box::new(make_hmd_display(lens, mode)));
	VtableRef::into_raw_mut(HasVtable::<IVRDisplayComponentVtable>::get_mut(display)) as *mut c_void
}

#[cfg(windows)]
fn create_display(lens: Rc<dyn LensClient>, mode: Mode) -> *mut c_void {
	let display = Box::leak(Box::new(make_hmd_display(lens, mode)));
	let generated = &IVRDisplayComponentVtableForHmdDisplay;
	let table = Box::leak(Box::new(IVRDisplayComponentVtable {
		GetWindowBounds: generated.GetWindowBounds,
		IsDisplayOnDesktop: generated.IsDisplayOnDesktop,
		IsDisplayRealDisplay: generated.IsDisplayRealDisplay,
		GetRecommendedRenderTargetSize: generated.GetRecommendedRenderTargetSize,
		GetEyeOutputViewport: generated.GetEyeOutputViewport,
		GetProjectionRaw: generated.GetProjectionRaw,
		ComputeDistortion: unsafe {
			std::mem::transmute::<ComputeDistortionCpp, _>(compute_distortion_cpp)
		},
		ComputeInverseDistortion: generated.ComputeInverseDistortion,
	}));
	unsafe { (*display.vtables_mut()).0 = VtableRef::new(table) };
	VtableRef::into_raw_mut(HasVtable::<IVRDisplayComponentVtable>::get_mut(display)) as *mut c_void
}

fn set_window_bounds(
	mode: Mode,
	pnX: *mut i32,
	pnY: *mut i32,
	pnWidth: *mut u32,
	pnHeight: *mut u32,
) {
	let Mode { width, height, .. } = mode;
	unsafe {
		*pnX = 0;
		*pnY = 0;
		*pnWidth = width;
		*pnHeight = height;
	}
}

fn set_recommended_render_target_size(mode: Mode, pnWidth: *mut u32, pnHeight: *mut u32) {
	let Mode { width, height, .. } = mode;
	unsafe {
		*pnWidth = width / 2;
		*pnHeight = height;
	}
}

fn set_eye_output_viewport(
	mode: Mode,
	eEye: EVREye,
	pnX: *mut u32,
	pnY: *mut u32,
	pnWidth: *mut u32,
	pnHeight: *mut u32,
) {
	let Mode { width, height, .. } = mode;
	unsafe {
		*pnX = if eEye == EVREye::Eye_Left {
			0
		} else {
			width / 2
		};
		*pnY = 0;
		*pnWidth = width / 2;
		*pnHeight = height;
	}
}

impl IVRDisplayComponent for HmdDisplay {
	fn GetWindowBounds(&self, pnX: *mut i32, pnY: *mut i32, pnWidth: *mut u32, pnHeight: *mut u32) {
		set_window_bounds(self.mode, pnX, pnY, pnWidth, pnHeight);
	}

	fn IsDisplayOnDesktop(&self) -> bool {
		false
	}

	fn IsDisplayRealDisplay(&self) -> bool {
		true
	}

	fn GetRecommendedRenderTargetSize(&self, pnWidth: *mut u32, pnHeight: *mut u32) {
		set_recommended_render_target_size(self.mode, pnWidth, pnHeight);
	}

	fn GetEyeOutputViewport(
		&self,
		eEye: EVREye,
		pnX: *mut u32,
		pnY: *mut u32,
		pnWidth: *mut u32,
		pnHeight: *mut u32,
	) {
		set_eye_output_viewport(self.mode, eEye, pnX, pnY, pnWidth, pnHeight);
	}

	fn GetProjectionRaw(
		&self,
		eEye: EVREye,
		pfLeft: *mut f32,
		pfRight: *mut f32,
		pfTop: *mut f32,
		pfBottom: *mut f32,
	) {
		let result = self.projections[map_eye(eEye) as usize];
		unsafe {
			*pfLeft = result.left;
			*pfRight = result.right;
			if self.inverse {
				*pfTop = result.bottom;
				*pfBottom = result.top;
			} else {
				*pfTop = result.top;
				*pfBottom = result.bottom;
			}
		}
	}

	fn ComputeDistortion(&self, eEye: EVREye, fU: f32, fV: f32) -> DistortionCoordinates_t {
		let distort = |lens: &dyn LensClient| -> Result<DistortionCoordinates_t> {
			let result = lens.distort(
				map_eye(eEye),
				[fU, if self.inverse { 1.0 - fV } else { fV }],
			)?;
			Ok(DistortionCoordinates_t {
				rfRed: result.red,
				rfGreen: result.green,
				rfBlue: result.blue,
			})
		};
		match distort(&*self.lens) {
			Ok(v) => v,
			Err(err) => {
				error!("failed: {}", err);
				distort(&StubClient).expect("stub distortion never fails")
			}
		}
	}

	fn ComputeInverseDistortion(
		&self,
		_pResult: *mut HmdVector2_t,
		_eEye: EVREye,
		_unChannel: u32,
		_fU: f32,
		_fV: f32,
	) -> i32 {
		0
	}
}

fn build_visibility_properties(lens: &dyn LensClient) -> Vec<Property> {
	if !VISIBILITY_MESHES.get() {
		info!("visibility meshes disabled via vivepro2.visibilityMeshes");
		return Vec::new();
	}

	let inverse = lens
		.project(Eye::Left)
		.map(|p| p.top > p.bottom)
		.unwrap_or(false);
	let standard_props = [
		ETrackedDeviceProperty::Prop_DisplayHiddenArea_Binary_Start,
		ETrackedDeviceProperty::Prop_DisplayHiddenArea_Standard_Right,
	];
	let inverse_props = [
		ETrackedDeviceProperty::Prop_DisplayHiddenArea_Inverse_Left,
		ETrackedDeviceProperty::Prop_DisplayHiddenArea_Inverse_Right,
	];
	let line_loop_props = [
		ETrackedDeviceProperty::Prop_DisplayHiddenArea_LineLoop_Left,
		ETrackedDeviceProperty::Prop_DisplayHiddenArea_LineLoop_Right,
	];

	let mut props = Vec::with_capacity(6);
	for (index, eye) in [Eye::Left, Eye::Right].into_iter().enumerate() {
		let boundary = visibility_boundary(lens, eye, inverse);
		if boundary.is_empty() {
			warn!("failed to build visibility boundary for {eye:?}");
			continue;
		}

		let meshes = triangulate_visibility(&boundary);
		info!(
			"visibility mesh eye={eye:?}: boundary={}, hidden_tris={}, visible_tris={}, line_vertices={}",
			boundary.len(),
			meshes.hidden.len() / 3,
			meshes.visible.len() / 3,
			meshes.line_loop.len()
		);

		let entries = [
			(standard_props[index], meshes.hidden),
			(inverse_props[index], meshes.visible),
			(line_loop_props[index], meshes.line_loop),
		];
		for (property, vertices) in entries {
			if !vertices.is_empty() {
				props.push(Property::new(
					property,
					PropertyValue::HiddenAreaMesh(vertices),
				));
			}
		}
	}

	props
}

#[cfg(test)]
mod ipd_filter_tests {
	use super::{
		ipd_hysteresis_lsbs, IpdFilter, IpdFilterAction, IPD_HYSTERESIS_MM, IPD_SETTLE_POLLS,
	};

	#[test]
	fn initial_and_zero_handling() {
		let mut f = IpdFilter::new(ipd_hysteresis_lsbs(IPD_HYSTERESIS_MM));
		assert_eq!(f.update(0), IpdFilterAction::Ignore);
		assert_eq!(f.update(6620), IpdFilterAction::Report);
		assert_eq!(f.update(6620), IpdFilterAction::Ignore);
		assert!(!f.turning);
	}

	#[test]
	fn observed_01mm_wobble_is_suppressed() {
		let mut f = IpdFilter::new(50);
		assert_eq!(f.update(6620), IpdFilterAction::Report);
		assert_eq!(f.update(6630), IpdFilterAction::Suppressed);
		assert_eq!(f.update(6630), IpdFilterAction::Ignore);
		assert_eq!(f.update(6620), IpdFilterAction::Suppressed);
		assert_eq!(f.update(6660), IpdFilterAction::Suppressed);
		assert_eq!(f.update(6650), IpdFilterAction::Suppressed);
		assert!(!f.turning);
		assert_eq!(f.last_reported, 6620);
	}

	#[test]
	fn turning_reports_every_change_then_settles_back_to_hysteresis() {
		let mut f = IpdFilter::new(50);
		assert_eq!(f.update(6620), IpdFilterAction::Report);
		assert_eq!(f.update(6660), IpdFilterAction::Suppressed);
		assert_eq!(f.update(6670), IpdFilterAction::Report);
		assert!(f.turning);

		assert_eq!(f.update(6675), IpdFilterAction::Report);
		assert_eq!(f.update(6680), IpdFilterAction::Report);
		assert_eq!(f.update(6670), IpdFilterAction::Report);
		assert_eq!(f.update(6660), IpdFilterAction::Report);

		for _ in 0..(IPD_SETTLE_POLLS - 1) {
			assert_eq!(f.update(6660), IpdFilterAction::Ignore);
			assert!(f.turning);
		}
		assert_eq!(f.update(6650), IpdFilterAction::Report);
		assert!(f.turning);

		for _ in 0..IPD_SETTLE_POLLS {
			assert_eq!(f.update(6650), IpdFilterAction::Ignore);
		}
		assert!(!f.turning);
		assert_eq!(f.last_reported, 6650);

		assert_eq!(f.update(6660), IpdFilterAction::Suppressed);
		assert_eq!(f.update(6690), IpdFilterAction::Suppressed);
		assert_eq!(f.update(6700), IpdFilterAction::Report);
		assert!(f.turning);
	}

	#[test]
	fn reset_reinitializes_on_reconnect() {
		let mut f = IpdFilter::new(50);
		assert_eq!(f.update(6620), IpdFilterAction::Report);
		assert_eq!(f.update(6670), IpdFilterAction::Report);
		assert!(f.turning);
		f.reset();
		assert!(!f.turning);
		assert_eq!(f.update(6625), IpdFilterAction::Report);
	}

	#[test]
	fn hysteresis_lsb_conversion_defaults_invalid_values() {
		assert_eq!(ipd_hysteresis_lsbs(0.5), 50);
		assert_eq!(ipd_hysteresis_lsbs(0.0), 50);
		assert_eq!(ipd_hysteresis_lsbs(f32::NAN), 50);
		assert_eq!(ipd_hysteresis_lsbs(0.25), 25);
	}
}

#[impl_vtables(ITrackedDeviceServerDriver)]
pub struct HmdDriver {
	real: &'static VtableRef<ITrackedDeviceServerDriverVtable>,
	display: *mut c_void,
	#[cfg(windows)]
	liquidvr_009: OnceLock<usize>,
	lens_model: Option<Arc<HtcLens>>,
	lens_inverse: bool,
	mode: Mode,
	status_updater_stop: Arc<AtomicBool>,
	status_updater_thread: Mutex<Option<thread::JoinHandle<()>>>,
	visibility_properties: Vec<Property>,
}

fn ipd_hysteresis_lsbs(mm: f32) -> u16 {
	let mm = if mm.is_finite() && mm > 0.0 {
		mm
	} else {
		IPD_HYSTERESIS_MM
	};
	(mm * IPD_RAW_PER_MM).round().clamp(1.0, 2000.0) as u16
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum IpdFilterAction {
	Ignore,
	Report,
	Suppressed,
}

fn eye_to_head_matrix(total_ipd_m: f32, head_depth_m: f32, left: bool) -> HmdMatrix34_t {
	let sign = if left { -0.5 } else { 0.5 };
	// C HmdMatrix34_t is row-major float[3][4]; crate field is [[f32; 3]; 4], so write flat.
	let vals = [
		1.0,
		0.0,
		0.0,
		sign * total_ipd_m,
		0.0,
		1.0,
		0.0,
		0.0,
		0.0,
		0.0,
		1.0,
		head_depth_m,
	];
	let mut mat = HmdMatrix34_t { m: [[0.0; 3]; 4] };
	for (dst, src) in mat.m.iter_mut().flatten().zip(vals) {
		*dst = src;
	}
	mat
}

fn read_head_depth_m(container: PropertyContainerHandle_t) -> f32 {
	let mut depth = 0.015f32;
	let mut entry = PropertyRead_t {
		prop: ETrackedDeviceProperty::Prop_UserHeadToEyeDepthMeters_Float,
		pvBuffer: (&mut depth as *mut f32).cast(),
		unBufferSize: std::mem::size_of::<f32>() as u32,
		unTag: k_unFloatPropertyTag,
		unRequiredBufferSize: 0,
		eError: ETrackedPropertyError::TrackedProp_Success,
	};
	let batch_err = PROPERTIES.ReadPropertyBatch(container, &mut entry, 1);
	if batch_err != ETrackedPropertyError::TrackedProp_Success
		|| entry.eError != ETrackedPropertyError::TrackedProp_Success
		|| !depth.is_finite()
	{
		return 0.015;
	}
	depth
}

fn push_eye_to_head_transform(container: PropertyContainerHandle_t, ipd_m: f32) {
	let total_ipd = ipd_m + IPD_OFFSET.get();
	let depth = read_head_depth_m(container);
	let left = eye_to_head_matrix(total_ipd, depth, true);
	let right = eye_to_head_matrix(total_ipd, depth, false);
	match get_interface::<IVRServerDriverHostVtable>(IVRServerDriverHost_Version) {
		Ok(host) => {
			host.SetDisplayEyeToHead(0, &left, &right);
			debug!(
				"eye-to-head pushed to host: total_ipd={total_ipd:.5}m left_x={:.5} right_x={:.5} z={depth:.4}m",
				-0.5 * total_ipd,
				0.5 * total_ipd
			);
		}
		Err(err) => {
			warn!("failed to get IVRServerDriverHost for SetDisplayEyeToHead: {err}");
		}
	}
}

#[cfg(test)]
mod eye_to_head_tests {
	use super::eye_to_head_matrix;

	#[test]
	fn matrix_matches_c_row_major_layout_and_signs() {
		let l = eye_to_head_matrix(0.066, 0.015, true);
		let r = eye_to_head_matrix(0.066, 0.015, false);
		let lf: Vec<f32> = l.m.iter().flatten().copied().collect();
		let rf: Vec<f32> = r.m.iter().flatten().copied().collect();
		assert_eq!(lf.len(), 12);
		assert!((lf[3] + 0.033).abs() < 1e-6);
		assert!((rf[3] - 0.033).abs() < 1e-6);
		assert!((lf[11] - 0.015).abs() < 1e-6);
		assert_eq!(lf[0], 1.0);
		assert_eq!(lf[5], 1.0);
		assert_eq!(lf[10], 1.0);
		assert_eq!(lf[7], 0.0);
	}
}

struct IpdFilter {
	last_reported: u16,
	last_sampled: u16,
	threshold_lsbs: u16,
	turning: bool,
	quiet_polls: u8,
}

impl IpdFilter {
	fn new(threshold_lsbs: u16) -> Self {
		Self {
			last_reported: 0,
			last_sampled: 0,
			threshold_lsbs: threshold_lsbs.max(1),
			turning: false,
			quiet_polls: 0,
		}
	}

	fn reset(&mut self) {
		self.last_reported = 0;
		self.last_sampled = 0;
		self.turning = false;
		self.quiet_polls = 0;
	}

	fn update(&mut self, ipd: u16) -> IpdFilterAction {
		if ipd == 0 {
			return IpdFilterAction::Ignore;
		}
		let sample_changed = ipd != self.last_sampled;
		self.last_sampled = ipd;
		if self.last_reported == 0 {
			self.last_reported = ipd;
			self.turning = false;
			self.quiet_polls = 0;
			return IpdFilterAction::Report;
		}
		if !self.turning {
			if ipd.abs_diff(self.last_reported) >= self.threshold_lsbs {
				self.turning = true;
				self.quiet_polls = 0;
				self.last_reported = ipd;
				return IpdFilterAction::Report;
			}
			return if sample_changed {
				IpdFilterAction::Suppressed
			} else {
				IpdFilterAction::Ignore
			};
		}
		if sample_changed {
			self.quiet_polls = 0;
			self.last_reported = ipd;
			return IpdFilterAction::Report;
		}
		self.quiet_polls = self.quiet_polls.saturating_add(1);
		if self.quiet_polls >= IPD_SETTLE_POLLS {
			self.turning = false;
			self.quiet_polls = 0;
			self.last_reported = ipd;
		}
		IpdFilterAction::Ignore
	}
}

fn run_status_updater(
	container: PropertyContainerHandle_t,
	mut input: HmdInput,
	mode: Mode,
	device_index: u32,
	last_dongle_prop: String,
	stop: &AtomicBool,
) -> Result<()> {
	let mut vive = ViveDevice::open_first()?;
	vive.set_status_polling(true)?;
	// let (overlay, overlay_ipd) = mpsc::channel();
	// if let Err(err) = thread::Builder::new()
	// 	.name("vive-ipd-overlay".to_owned())
	// 	.spawn(move || run_ipd_overlay(overlay_ipd))
	// {
	// 	warn!("failed to spawn ipd overlay: {err}");
	// }
	let mut audio_keys = HmdAudioKeys::default();
	let mut ipd_filter = IpdFilter::new(ipd_hysteresis_lsbs(IPD_HYSTERESIS_MM));
	info!(
		"IPD hysteresis: {:.2} mm ({} raw LSBs, settle after {} unchanged polls)",
		IPD_HYSTERESIS_MM, ipd_filter.threshold_lsbs, IPD_SETTLE_POLLS
	);
	let mut last_status = Instant::now();
	// Real-time brightness: follow SteamVR's analog-gain slider (analogGain),
	// which the Video-settings brightness slider writes.
	let mut last_brightness = brightness_from_gain(ANALOG_GAIN.get());
	let mut brightness_demand_val = 0.0f32;
	let mut last_brightness_tick = Instant::now();
	let mut last_auto_log = Instant::now();
	let mut last_nc = NOISE_CANCEL.get();
	let mut last_sound_boost = SOUND_BOOST.get();
	let mut last_dongle_prop_tick = Instant::now();
	let mut last_dongle_prop = last_dongle_prop;
	while !stop.load(Ordering::Relaxed) {
		if last_dongle_prop_tick.elapsed() >= Duration::from_secs(2) {
			last_dongle_prop_tick = Instant::now();
			crate::driver::receivers::refresh_wireless_dongle_prop(
				container,
				&mut last_dongle_prop,
			);
		}
		let manual_brightness = brightness_from_gain(ANALOG_GAIN.get());
		let dt_s = last_brightness_tick
			.elapsed()
			.as_secs_f32()
			.clamp(0.001, 0.5);
		last_brightness_tick = Instant::now();
		let mut auto_active = false;
		let mut demand_target = 0.0f32;
		let mut mean_lum = 0.0f32;
		let mut bright_frac = 0.0f32;
		if AUTO_BRIGHTNESS.get() {
			let lum_sample = {
				#[cfg(windows)]
				{
					crate::driver::self_009_liquidvr::latest_luminance()
				}
				#[cfg(not(windows))]
				{
					None
				}
			};
			if let Some((sampled_at, ml, bf)) = lum_sample {
				if sampled_at.elapsed() < AUTO_LUM_FRESH {
					auto_active = true;
					mean_lum = ml;
					bright_frac = bf;
					demand_target = auto_brightness_demand(ml, bf);
				}
			}
		}
		let demand_rate = if demand_target > brightness_demand_val {
			AUTO_DIM_DEMAND_RATE
		} else {
			AUTO_RESTORE_DEMAND_RATE
		};
		let demand_step = demand_rate * dt_s;
		if demand_target > brightness_demand_val + demand_step {
			brightness_demand_val += demand_step;
		} else if demand_target < brightness_demand_val - demand_step {
			brightness_demand_val -= demand_step;
		} else {
			brightness_demand_val = demand_target;
		}
		let dim_range = manual_brightness.saturating_sub(MIN_BRIGHTNESS) as f32;
		let brightness =
			(manual_brightness as f32 - brightness_demand_val * dim_range).round() as u8;
		if brightness != last_brightness {
			last_brightness = brightness;
			if let Err(e) = vive.set_brightness(brightness) {
				warn!("brightness update failed: {e}");
			}
		}
		if AUTO_BRIGHTNESS.get() && last_auto_log.elapsed() >= Duration::from_secs(1) {
			last_auto_log = Instant::now();
			info!("auto brightness: meanLum={mean_lum:.3} brightFrac={bright_frac:.3} demandTarget={demand_target:.3} demandVal={brightness_demand_val:.3} manual={manual_brightness} panel={brightness} active={auto_active}");
		}
		// Real-time microphone noise cancellation: follow the vivepro2.noiseCancel
		// toggle in the Vive Pro 2 settings section; applies without a restart.
		let nc = NOISE_CANCEL.get();
		if nc != last_nc {
			last_nc = nc;
			if let Err(e) = vive.toggle_noise_canceling(nc) {
				warn!("noise-cancel update failed: {e}");
			}
		}
		let sound_boost = SOUND_BOOST.get();
		if sound_boost != last_sound_boost {
			last_sound_boost = sound_boost;
			if let Err(e) = vive.set_sound_boost(sound_boost) {
				warn!("sound-boost update failed: {e}");
			}
		}
		match vive.read_status(500) {
			Ok(Some(status)) => {
				last_status = Instant::now();
				if let Err(e) = input.update(&status) {
					warn!("hmd input update failed: {e}")
				}
				let audio_update = audio_keys.update(
					status,
					HmdAudioSettings {
						volume: VOLUME.get().clamp(0, 100) as u8,
						mic_muted: MIC_MUTED.get(),
						volume_limit: VOLUME_LIMIT.get(),
						volume_limit_percent: VOLUME_LIMIT_PERCENT.get().clamp(0, 100) as u8,
					},
				);
				if let Some(volume) = audio_update.volume {
					VOLUME.set(volume as i32);
				}
				if let Some(muted) = audio_update.mic_muted {
					MIC_MUTED.set(muted);
				}
				let prev_reported = ipd_filter.last_reported;
				match ipd_filter.update(status.ipd) {
					IpdFilterAction::Report => {
						info!(
							"ipd reported: {}m (raw {}, prev_reported={}, delta={:+} LSB, ipd_adc={}, report_size=0x{:02x})",
							status.ipd_meters(),
							status.ipd,
							prev_reported,
							status.ipd as i32 - prev_reported as i32,
							status.ipd_adc,
							status.report_size
						);
						set_properties(
							container,
							vec![Property::new(
								ETrackedDeviceProperty::Prop_UserIpdMeters_Float,
								PropertyValue::Float(status.ipd_meters()),
							)],
						);
						push_eye_to_head_transform(container, status.ipd_meters());
					}
					IpdFilterAction::Suppressed => {
						debug!(
							"ipd suppressed by hysteresis: raw {} ({:.2} mm), prev_reported {} ({:.2} mm), delta={:+} LSB, ipd_adc={}, report_size=0x{:02x}",
							status.ipd,
							status.ipd as f32 * 0.01,
							prev_reported,
							prev_reported as f32 * 0.01,
							status.ipd as i32 - prev_reported as i32,
							status.ipd_adc,
							status.report_size
						);
					}
					IpdFilterAction::Ignore => {}
				}
			}
			Ok(None) if last_status.elapsed() > STATUS_TIMEOUT => {
				warn!("no hmd status reports, re-enabling polling");
				if let Err(e) = vive.set_status_polling(true) {
					warn!("status polling re-enable failed: {e}");
				}
				last_status = Instant::now();
			}
			Ok(None) => {}
			Err(err) => {
				// Cable yank / linkbox power loss. Previously this error unwound
				// the whole thread (finding 1): status polling, IPD, HMD buttons
				// and the brightness mirror died for the rest of the session, and
				// nothing reprogrammed the video bridge (finding 2: `set_mode`
				// only ever ran in `prepare_hmd` at Init), so a power-cycled
				// bridge stayed dark until SteamVR restarted. Watch for
				// re-enumeration instead and replay the bridge bring-up.
				warn!("hmd hid error ({err}); watching for reconnect");
				if !wait_for_reconnect(&mut vive, mode, stop) {
					return Ok(());
				}
				// Re-supply the DSC/display table that Activate sets at boot. The
				// compositor consumes props 2110/2111/2112 (DSC) only at mode-set,
				// and the reconnect path never re-ran this, so after a yank the
				// GPU-side DSC engine was never re-armed -> DSC-only black. Same
				// values, idempotent.
				set_hmd_properties(container, mode);
				// Bridge is back and reporting; nudge the compositor to re-modeset.
				nudge_compositor_remodeset(device_index, mode);
				ipd_filter.reset();
				last_status = Instant::now();
				last_brightness = brightness_from_gain(ANALOG_GAIN.get());
				last_nc = NOISE_CANCEL.get();
			}
		}
	}
	Ok(())
}

/// Blocks until the HMD re-enumerates on the bus (or `stop` is requested),
/// then replays the bridge bring-up that `prepare_hmd` performs at Init:
/// codec registers + panel-ready, the display mode (which ends in a
/// `chipreset` that can drop the HID interface again - hence the second
/// reopen), status polling, noise-cancel and brightness. Returns false only
/// when `stop` was requested while watching.
fn wait_for_reconnect(vive: &mut ViveDevice, mode: Mode, stop: &AtomicBool) -> bool {
	while !stop.load(Ordering::Relaxed) {
		thread::sleep(Duration::from_millis(500));
		if let Ok(fresh) = ViveDevice::open_first() {
			*vive = fresh;
			break;
		}
	}
	if stop.load(Ordering::Relaxed) {
		return false;
	}
	info!("hmd reappeared; reprogramming bridge for mode {}", mode.id);
	for attempt in 1..=2 {
		// The HID interface can appear before the bridge's MCU has finished
		// booting; writes that land mid-boot are accepted but never take
		// effect. Settle before touching the bridge.
		thread::sleep(Duration::from_millis(2000));
		if let Err(e) = vive.prepare_display() {
			warn!("reconnect: prepare_display failed: {e}");
		}
		if let Err(e) = vive.set_mode(mode.id) {
			warn!("reconnect: set_mode failed: {e}");
		}
		// The `chipreset` inside set_mode settles the bridge and may
		// re-enumerate the HID interface; give it time and pick up the fresh
		// handle if so.
		thread::sleep(Duration::from_millis(1500));
		if let Ok(fresh) = ViveDevice::open_first() {
			*vive = fresh;
		}
		if let Err(e) = vive.set_status_polling(true) {
			warn!("reconnect: status polling enable failed: {e}");
		}
		// Verify the bridge is actually alive this time: a status report
		// proves the MCU is up and the HID path is live, not just accepted.
		let mut alive = false;
		for _ in 0..8 {
			match vive.read_status(250) {
				Ok(Some(_)) => {
					alive = true;
					break;
				}
				Ok(None) => {}
				Err(_) => break,
			}
		}
		if alive {
			info!("bridge reprogrammed and reporting status (attempt {attempt})");
			if let Err(e) = vive.toggle_noise_canceling(NOISE_CANCEL.get()) {
				warn!("reconnect: noise-cancel re-apply failed: {e}");
			}
			if let Err(e) = vive.set_sound_boost(SOUND_BOOST.get()) {
				warn!("reconnect: sound-boost re-apply failed: {e}");
			}
			if let Err(e) = vive.set_brightness(brightness_from_gain(ANALOG_GAIN.get())) {
				warn!("reconnect: brightness re-apply failed: {e}");
			}
			return true;
		}
		warn!("bridge not reporting after reprogram (attempt {attempt}); retrying");
	}
	warn!("resuming status loop without bridge verification");
	if let Err(e) = vive.toggle_noise_canceling(NOISE_CANCEL.get()) {
		warn!("reconnect: noise-cancel re-apply failed: {e}");
	}
	if let Err(e) = vive.set_sound_boost(SOUND_BOOST.get()) {
		warn!("reconnect: sound-boost re-apply failed: {e}");
	}
	if let Err(e) = vive.set_brightness(brightness_from_gain(ANALOG_GAIN.get())) {
		warn!("reconnect: brightness re-apply failed: {e}");
	}
	true
}

/// Empirical re-modeset trigger (see `agents/reconnect-black-screen.md`).
///
/// After a yank the compositor's NvAPI direct-mode display goes stale and never
/// re-runs `Creating nvapi display`, so the HMD stays black even though the bridge
/// has been reprogrammed and the DP sink re-locked. `SetRecommendedRenderTargetSize`
/// is the only push-based driver -> compositor lever that touches the display path;
/// re-asserting the current per-eye render-target size may make the compositor
/// re-evaluate and re-create its display. Empirically a no-op (confirmed
/// 2026-12-20): the compositor ignores it and never re-runs `Creating nvapi
/// display`. Kept as a hook in case a push-based re-modeset lever is found.
fn nudge_compositor_remodeset(device_index: u32, mode: Mode) {
	let host = match get_interface::<IVRServerDriverHostVtable>(IVRServerDriverHost_Version) {
		Ok(host) => host,
		Err(err) => {
			warn!("remodeset nudge: driver host unavailable: {err}");
			return;
		}
	};
	// Per-eye render-target size, matching IVRDisplayComponent::GetRecommendedRenderTargetSize.
	let (width, height) = (mode.width / 2, mode.height);
	info!(
		"remodeset nudge: SetRecommendedRenderTargetSize(device {device_index}, {width}x{height})"
	);
	host.SetRecommendedRenderTargetSize(device_index, width, height);
}

impl ITrackedDeviceServerDriver for HmdDriver {
	fn Activate(&self, unObjectId: u32) -> EVRInitError {
		let res = self.real.Activate(unObjectId);
		if res != EVRInitError::VRInitError_None {
			return res;
		}
		info!("hmd activated as device {unObjectId}");
		let container = PROPERTIES.TrackedDeviceToPropertyContainer(unObjectId);
		log_hmd_timing_properties(container, "before set_hmd_properties");
		set_hmd_properties(container, self.mode);
		let mut last_dongle_prop = String::new();
		crate::driver::receivers::refresh_wireless_dongle_prop(container, &mut last_dongle_prop);
		log_hmd_timing_properties(container, "after set_hmd_properties");
		if !self.visibility_properties.is_empty() {
			set_properties(container, self.visibility_properties.clone());
		}
		if let Err(err) = ViveDevice::open_first().and_then(|vive| vive.set_panel_ready()) {
			warn!("failed to enable hmd panel: {err}");
		}

		self.status_updater_stop.store(false, Ordering::Relaxed);
		let stop = self.status_updater_stop.clone();
		let mode = self.mode;
		let device_index = unObjectId;
		match thread::Builder::new()
			.name("vive-status".to_owned())
			.spawn(move || {
				if let Err(err) = HmdInput::new(container).and_then(|input| {
					run_status_updater(
						container,
						input,
						mode,
						device_index,
						last_dongle_prop,
						&stop,
					)
				}) {
					error!("status updater failed: {err}");
				}
			}) {
			Ok(handle) => {
				*self
					.status_updater_thread
					.lock()
					.expect("status updater lock") = Some(handle);
			}
			Err(err) => error!("failed to spawn status updater: {err}"),
		}

		EVRInitError::VRInitError_None
	}

	fn Deactivate(&self) {
		self.status_updater_stop.store(true, Ordering::Relaxed);
		if let Some(handle) = self
			.status_updater_thread
			.lock()
			.expect("status updater lock")
			.take()
		{
			if handle.join().is_err() {
				warn!("status updater thread panicked");
			}
		}
		if let Err(err) = ViveDevice::open_first().and_then(|vive| vive.set_panel_standby()) {
			warn!("failed to put hmd panel in standby: {err}");
		}
		self.real.Deactivate()
	}

	fn EnterStandby(&self) {
		self.real.EnterStandby()
	}

	fn GetComponent(&self, pchComponentNameAndVersion: *const c_char) -> *mut c_void {
		let name = unsafe { CStr::from_ptr(pchComponentNameAndVersion) };
		info!("getting {name:?} hmd component");
		let real = self.real.GetComponent(pchComponentNameAndVersion);
		if name == unsafe { CStr::from_ptr(IVRDisplayComponent_Version) } {
			info!("replacing hmd display");
			self.display
		} else if name == unsafe { CStr::from_ptr(IVRDriverDirectModeComponent_Version) } {
			let backend = DIRECT_MODE_BACKEND.get();
			info!(
				"DirectMode component request: underlying null={} (vivepro2.directModeBackend={backend})",
				real.is_null()
			);
			#[cfg(windows)]
			if backend.eq_ignore_ascii_case("liquidvr009") {
				let ours = *self.liquidvr_009.get_or_init(|| {
					crate::driver::self_009_liquidvr::create_ptr(
						self.lens_model.clone(),
						self.lens_inverse,
						self.mode,
					) as usize
				}) as *mut c_void;
				if !ours.is_null() {
					return ours;
				}
				warn!("liquidvr009 unavailable; falling back to native DirectMode component");
			}
			real
		} else {
			real
		}
	}

	fn DebugRequest(
		&self,
		pchRequest: *const c_char,
		pchResponseBuffer: *mut c_char,
		unResponseBufferSize: u32,
	) {
		self.real
			.DebugRequest(pchRequest, pchResponseBuffer, unResponseBufferSize)
	}

	fn GetPose(&self) -> DriverPose_t {
		self.real.GetPose()
	}
}

struct PreparedHmd {
	display: *mut c_void,
	visibility_properties: Vec<Property>,
	mode: Mode,
	lens_model: Option<Arc<HtcLens>>,
	lens_inverse: bool,
}
unsafe impl Send for PreparedHmd {}
unsafe impl Sync for PreparedHmd {}

static PREPARED_HMD: OnceLock<PreparedHmd> = OnceLock::new();

fn wrap_hmd(
	serial: *const c_char,
	real: *const VtableRef<ITrackedDeviceServerDriverVtable>,
) -> Result<*const VtableRef<ITrackedDeviceServerDriverVtable>> {
	let prepared = PREPARED_HMD
		.get()
		.ok_or(Error::Internal("hmd is not prepared"))?;
	let serial = unsafe { CStr::from_ptr(serial) }.to_string_lossy();
	SteamDevice::open(&serial)?;
	info!("wrapping hmd {serial}");
	let hmd = Box::leak(Box::new(WithVtables::new(HmdDriver {
		real: unsafe { VtableRef::from_raw(real) },
		display: prepared.display,
		#[cfg(windows)]
		liquidvr_009: OnceLock::new(),
		lens_model: prepared.lens_model.clone(),
		lens_inverse: prepared.lens_inverse,
		mode: prepared.mode,
		status_updater_stop: Default::default(),
		status_updater_thread: Default::default(),
		visibility_properties: prepared.visibility_properties.clone(),
	})));
	Ok(HasVtable::<ITrackedDeviceServerDriverVtable>::get(hmd))
}

unsafe extern "C" fn tracked_device_added(
	host: &VtableRef<IVRServerDriverHostVtable>,
	pchDeviceSerialNumber: *const c_char,
	eDeviceClass: ETrackedDeviceClass,
	pDriver: *const VtableRef<ITrackedDeviceServerDriverVtable>,
) -> bool {
	let driver = if eDeviceClass == ETrackedDeviceClass::TrackedDeviceClass_HMD {
		wrap_hmd(pchDeviceSerialNumber, pDriver).unwrap_or_else(|err| {
			warn!("not wrapping hmd: {err}");
			pDriver
		})
	} else {
		pDriver
	};
	real_tracked_device_added()(host, pchDeviceSerialNumber, eDeviceClass, driver)
}

pub fn prepare_hmd() -> Result<()> {
	let vive = ViveDevice::open_first()?;
	vive.prepare_display()?;

	let mode = {
		let res = HMD_RESOLUTION.get();
		let modes = vive.query_modes();
		let mode = *modes.iter().find(|m| m.id == res as u8).unwrap_or(
			modes
				.first()
				.expect("device has at least one mode if opened"),
		);
		HMD_RESOLUTION.set(mode.id as i32);

		info!(
			"setting display mode {}: {}x{} at {} Hz",
			mode.id, mode.width, mode.height, mode.frame_rate
		);
		vive.set_mode(mode.id)?;
		mode
	};
	{
		let nc = NOISE_CANCEL.get();
		NOISE_CANCEL.set(nc);

		vive.toggle_noise_canceling(nc)?;
		vive.set_sound_boost(SOUND_BOOST.get())?;
	}
	{
		// Brightness is driven at runtime by SteamVR's analog-gain slider
		// (steamvr.analogGain); apply the current value here and let the
		// status-thread watcher keep it in sync.
		let configured_gain = ANALOG_GAIN.get();
		let gain = normalized_gain(configured_gain);
		if configured_gain != gain {
			info!("normalizing steamvr.analogGain from {configured_gain} to {gain}");
			ANALOG_GAIN.set(gain);
		}
		let brightness = brightness_from_gain(gain);
		info!("display brightness: gain {gain:.3} -> {brightness}");
		vive.set_brightness(brightness)?;
	}

	let vive_config = vive.read_config()?;

	let lens_json = vive_config.inhouse_lens_correction.clone();
	let mut builtin_lens: Option<Rc<dyn LensClient>> = None;
	if LENS_BACKEND.get().eq_ignore_ascii_case("dll") {
		info!("using LibLensDistortion.dll lens model (vivepro2.lensBackend=dll)");
	} else {
		match HtcLens::from_inhouse_json(lens_json.clone()) {
			Ok(model) => {
				info!("using built-in pure-Rust HTC lens model (vivepro2.lensBackend=htc)");
				builtin_lens = Some(Rc::new(model));
			}
			Err(err) => {
				warn!("built-in HTC lens model failed to load ({err}); falling back to LibLensDistortion.dll");
			}
		}
	}
	let lens = builtin_lens.unwrap_or_else(|| {
		LensLibrary::new()
			.and_then(|e| {
				e.set_config(lens_json.clone())?;
				Ok(e)
			})
			.map(|v| Rc::new(v) as Rc<dyn LensClient>)
			.unwrap_or_else(|e| {
				fatal(format!("Lens distortion library is failed to load, HMD image most probaly will be distorted and unusable.\nError: {e}"));
				Rc::new(StubClient)
			})
	});

	let mesh_build_start = Instant::now();
	let visibility_properties = build_visibility_properties(lens.as_ref());
	info!(
		"visibility mesh build finished in {:?} ({} properties)",
		mesh_build_start.elapsed(),
		visibility_properties.len()
	);
	let lens_model = HtcLens::from_inhouse_json(lens_json.clone())
		.ok()
		.map(Arc::new);
	let lens_inverse = lens
		.project(Eye::Left)
		.map(|p| p.top > p.bottom)
		.unwrap_or(false);
	let display = create_display(lens, mode);
	PREPARED_HMD
		.set(PreparedHmd {
			display,
			visibility_properties,
			mode,
			lens_model,
			lens_inverse,
		})
		.map_err(|_| Error::Internal("hmd is already prepared"))?;

	hook_tracked_device_added(tracked_device_added)
}

#[cfg(not(windows))]
fn fatal(s: String) {
	let zenity = var_os("STEAM_ZENITY").unwrap_or_else(|| OsString::from("zenity"));
	let mut cmd = Command::new(zenity);
	cmd.arg("--no-wrap").arg("--error").arg("--text").arg(&s);
	match cmd.spawn().and_then(|p| p.wait_with_output()) {
		Ok(v) => {
			info!(
				"zenity finished: {}\n{:?}\n{:?}",
				v.status, v.stdout, v.stderr
			)
		}
		Err(e) => {
			warn!("fatal error {s} remains unnoticed: {e}")
		}
	}
}

#[cfg(windows)]
fn fatal(s: String) {
	#[link(name = "user32")]
	unsafe extern "system" {
		fn MessageBoxW(
			window: *mut c_void,
			text: *const u16,
			caption: *const u16,
			kind: u32,
		) -> i32;
	}
	const MB_ICONERROR: u32 = 0x10;

	let text = s.encode_utf16().chain(Some(0)).collect::<Vec<_>>();
	let caption = "Vive Pro 2 driver\0".encode_utf16().collect::<Vec<_>>();
	unsafe {
		MessageBoxW(
			std::ptr::null_mut(),
			text.as_ptr(),
			caption.as_ptr(),
			MB_ICONERROR,
		)
	};
}
