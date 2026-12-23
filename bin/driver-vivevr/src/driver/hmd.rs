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
		direct_mode::DirectModeAdapter,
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
use tracing::{error, info, instrument, warn};
use vive_hid::{Mode, SteamDevice, ViveDevice, MAX_BRIGHTNESS, MIN_BRIGHTNESS};
use super::hidden_mesh::{triangulate_visibility, EyeVisibilityMeshes};
use super::distortion_mesh::{build_smart_distortion_mesh, compare_smart_distortion_mesh, SmartDistortionMesh};

use crate::openvr::{
	DistortionCoordinates_t, DriverPose_t, ETrackedDeviceClass, EVREye, EVRInitError,
	ITrackedDeviceServerDriver, ITrackedDeviceServerDriverVtable, IVRDisplayComponent,
	IVRDisplayComponentVtable, IVRDisplayComponent_Version, IVRDriverDirectModeComponent_Version,
	IVRServerDriverHost, IVRServerDriverHostVtable, IVRServerDriverHost_Version,
};


const HMD_RESOLUTION: Setting<i32> = setting!("vivepro2", "resolution");
const NOISE_CANCEL: Setting<bool> = setting!("vivepro2", "noiseCancel");
const SMART_DISTORTION: Setting<bool> = setting!("vivepro2", "smartDistortion");
const PROJECTION_NEGATE_Y: Setting<bool> = setting!("vivepro2", "projectionNegateY");
const VOLUME: Setting<i32> = setting!("vivepro2", "volume");
const MIC_MUTED: Setting<bool> = setting!("vivepro2", "micMuted");
const VOLUME_LIMIT: Setting<bool> = setting!("vivepro2", "volumeLimit");
const VOLUME_LIMIT_PERCENT: Setting<i32> = setting!("vivepro2", "volumeLimitPercent");
const SOUND_BOOST: Setting<bool> = setting!("vivepro2", "soundBoost");
const LENS_BACKEND: Setting<String> = setting!("vivepro2", "lensBackend");
const DIRECT_MODE_BACKEND: Setting<String> = setting!("vivepro2", "directModeBackend");
const VSYNC_TO_PHOTONS: Setting<f32> = setting!("vivepro2", "vsyncToPhotons");
const PHOTONS_TO_VBLANK: Setting<f32> = setting!("vivepro2", "photonsToVblank");
// SteamVR's built-in HMD brightness slider writes this global setting; the
// driver mirrors it onto the panel's setbrightness command in real time.
const ANALOG_GAIN: Setting<f32> = setting!("steamvr", "analogGain");

const STATUS_TIMEOUT: Duration = Duration::from_secs(2);
const HEAD_TO_EYE_DEPTH_METERS: f32 = 0.015;
type HiddenAreaMeshes = [EyeVisibilityMeshes; 2];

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
			ETrackedDeviceProperty::Prop_UserHeadToEyeDepthMeters_Float,
			PropertyValue::Float(HEAD_TO_EYE_DEPTH_METERS),
		),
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
	set_properties(container, props);
}

fn build_hidden_area_meshes(
	lens: &dyn LensClient,
) -> HiddenAreaMeshes {
	[Eye::Left, Eye::Right].map(|eye| {
		match lens.hidden_mesh_boundary(eye) {
			Ok(mut boundary) if !boundary.is_empty() => {

				// Experimental visibility mesh expansion.
				for point in boundary.iter_mut() {
					let dx = point[0] - 0.5;
					let dy = point[1] - 0.5;

					let max_component = dx.abs().max(dy.abs());

					if max_component > 0.0 {
						let scale = VISIBILITY_MESH_EXPANSION
						.min(0.5 / max_component);

						point[0] = 0.5 + dx * scale;
						point[1] = 0.5 + dy * scale;
					}
				}

				// Generate all three visibility mesh types.
				let meshes = triangulate_visibility(&boundary);

				info!(
					"[VISIBILITY] eye={:?}, expansion={:.3}, \
					boundary={}, hidden_triangles={}, \
					visible_triangles={}, line_vertices={}",
					eye,
					VISIBILITY_MESH_EXPANSION,
					boundary.len(),
					  meshes.hidden.len() / 3,
					  meshes.visible.len() / 3,
					  meshes.line_loop.len(),
				);

				meshes
			}

			Ok(_) => EyeVisibilityMeshes::default(),

								Err(err) => {
									warn!(
										"Failed to generate visibility meshes: {err}"
									);

									EyeVisibilityMeshes::default()
								}
		}
	})
}

		//Compiletime switches to enable/disable all three HTC-Meshtypes
		// Keep this on, unless you want to experiment with the different meshtypes
		const ENABLE_HIDDEN_MESH: bool = true;
		const ENABLE_VISIBLE_MESH: bool = true;
		const ENABLE_LINE_LOOP: bool = true;
		// Float to increase the visible mesh area. CAUTION: Anything greater than 1.0 can and will make pixels outside the normal visible area be displayed and may distract you and decrease performance
		const VISIBILITY_MESH_EXPANSION: f32 = 1.0;




		fn set_hidden_area_meshes(
			container: PropertyContainerHandle_t,
			meshes: &HiddenAreaMeshes,
		) {
			use ETrackedDeviceProperty::*;

			let hidden_properties = [
				Prop_DisplayHiddenArea_Binary_Start,
				Prop_DisplayHiddenArea_Standard_Right,
			];

			let visible_properties = [
				Prop_DisplayHiddenArea_Inverse_Left,
				Prop_DisplayHiddenArea_Inverse_Right,
			];

			let line_properties = [
				Prop_DisplayHiddenArea_LineLoop_Left,
				Prop_DisplayHiddenArea_LineLoop_Right,
			];

			let mut props = Vec::with_capacity(6);

			for (eye, mesh) in meshes.iter().enumerate() {
				let entries = [
					(
						ENABLE_HIDDEN_MESH,
						hidden_properties[eye],
						"hidden",
						&mesh.hidden,
					),
					(
						ENABLE_VISIBLE_MESH,
						visible_properties[eye],
						"visible",
						&mesh.visible,
					),
					(
						ENABLE_LINE_LOOP,
						line_properties[eye],
						"line_loop",
						&mesh.line_loop,
					),
				];

				for (enabled, property, kind, vertices) in entries {
					if !enabled || vertices.is_empty() {
						continue;
					}

					info!(
						"[VISIBILITY] Registering: \
						eye={}, type={}, property={}, \
						vertices={}, bytes={}",
						eye,
						kind,
						property as u32,
						vertices.len(),
												vertices.len() * 8,
					);

					props.push(Property::new(
						property,
						PropertyValue::HiddenAreaMesh(
							vertices.clone(),
						),
					));
				}
			}

			if !props.is_empty() {
				set_properties(container, props);
			}
		}
#[impl_vtables(IVRDisplayComponent)]
struct HmdDisplay {
	lens: Rc<dyn LensClient>,
	mode: Mode,
	projections: [LeftRightTopBottom; 2],
	smart_mesh: Option<SmartDistortionMesh>,
	projection_negate_y: bool,
	render_size: (u32, u32),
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

fn make_hmd_display(lens: Rc<dyn LensClient>, mode: Mode, smart_mesh: Option<SmartDistortionMesh>, render_size: (u32, u32)) -> WithVtables<HmdDisplay> {
	let projections = [Eye::Left, Eye::Right].map(|eye| {
		lens.project(eye).unwrap_or_else(|err| {
			error!("failed to query lens projection: {err}");
			StubClient
				.project(eye)
				.expect("stub projection never fails")
		})
	});
	let inverse = lens.matrix_needs_inversion().unwrap_or_else(|err| {
		warn!("failed to query matrix orientation: {err}; using cached projection");
		projections[0].top > projections[0].bottom
	});
	WithVtables::new(HmdDisplay {
		lens,
		mode,
		projections,
		inverse,
		smart_mesh,
		projection_negate_y: PROJECTION_NEGATE_Y.get(),
		render_size,
	})
}

#[cfg(not(windows))]
fn create_display(lens: Rc<dyn LensClient>, mode: Mode, smart_mesh: Option<SmartDistortionMesh>, render_size: (u32, u32)) -> *mut c_void {
	let display = Box::leak(Box::new(make_hmd_display(lens, mode, smart_mesh, render_size)));
	VtableRef::into_raw_mut(HasVtable::<IVRDisplayComponentVtable>::get_mut(display)) as *mut c_void
}

#[cfg(windows)]
fn create_display(lens: Rc<dyn LensClient>, mode: Mode, smart_mesh: Option<SmartDistortionMesh>, render_size: (u32, u32)) -> *mut c_void {
	let display = Box::leak(Box::new(make_hmd_display(lens, mode, smart_mesh, render_size)));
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

fn recommended_render_size(lens: &dyn LensClient, mode: Mode) -> (u32, u32) {
	let scale = match lens.get_enlarge_ratio() {
		Ok(v) if v.is_finite() && v > 0.0 => v,
		Ok(v) => { warn!("Invalid LDC enlarge ratio: {v}"); 1.0 }
		Err(err) => { warn!("Failed to get LDC enlarge ratio: {err}"); 1.0 }
	};
	let width = (((mode.width / 2) as f32 * scale) as u32 & !1).max(2);
	let height = ((mode.height as f32 * scale) as u32 & !1).max(2);
	info!("Recommended render target: {width}x{height}, enlarge_ratio={scale}");
	(width, height)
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
	#[instrument(skip(self))]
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
		unsafe {
			*pnWidth = self.render_size.0;
			*pnHeight = self.render_size.1;
		}
	}


	#[instrument(skip(self))]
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

	#[instrument(skip(self))]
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
			if self.inverse && self.projection_negate_y {
				*pfTop = -result.top;
				*pfBottom = -result.bottom;
			} else if self.inverse {
				*pfTop = result.bottom;
				*pfBottom = result.top;
			} else {
				*pfTop = result.top;
				*pfBottom = result.bottom;
			}
			info!("[LDC-DIAG] {eEye:?} SteamVR LRTB: [{:.9}, {:.9}, {:.9}, {:.9}], matrix_needs_inversion={}, projectionNegateY={}",
				*pfLeft, *pfRight, *pfTop, *pfBottom, self.inverse, self.projection_negate_y);
		}
	}

	#[instrument(skip(self))]
	fn ComputeDistortion(&self, eEye: EVREye, fU: f32, fV: f32) -> DistortionCoordinates_t {
		let eye = map_eye(eEye);
		let uv = [fU, if self.inverse { 1.0 - fV } else { fV }];
		let result = match self.smart_mesh.as_ref().and_then(|mesh| mesh.interpolate(eye, uv)) {
			Some(result) => Ok(result),
			None => self.lens.distort(eye, uv),
		};
		match result {
			Ok(result) => {
				if fU == 0.5 && fV == 0.5 {
					info!("[LDC-SAMPLE] eye={eEye:?}, input={uv:?}, red={:?}, green={:?}, blue={:?}",
						result.red, result.green, result.blue);
				}
				DistortionCoordinates_t { rfRed: result.red, rfGreen: result.green, rfBlue: result.blue }
			}
			Err(err) => {
				error!("failed: {err}");
				DistortionCoordinates_t { rfRed: uv, rfGreen: uv, rfBlue: uv }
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

#[impl_vtables(ITrackedDeviceServerDriver)]
pub struct HmdDriver {
	real: &'static VtableRef<ITrackedDeviceServerDriverVtable>,
	display: *mut c_void,
	direct_mode: OnceLock<usize>,
	#[cfg(windows)]
	direct_mode_009: OnceLock<usize>,
	mode: Mode,
	status_updater_stop: Arc<AtomicBool>,
	hidden_area_meshes: HiddenAreaMeshes,
	render_size: (u32, u32),
	status_updater_thread: Mutex<Option<thread::JoinHandle<()>>>,
}
fn update_eye_to_head(
	device_index: u32,
	ipd_meters: f32,
) -> Result<()> {
	let host: &VtableRef<IVRServerDriverHostVtable> =
	get_interface(IVRServerDriverHost_Version)?;

	//Experimental calculation based on measurements, that htc adds 0,4mm to the IPD
	// const HTC_IPD_OFFSET_M: f32 = 0.0004;
	// let half_ipd = (ipd_meters + HTC_IPD_OFFSET_M) * 0.5;
	//Experimental calculation 2 with rounding to the next full mm
	// let half_ipd = (ipd_meters * 1000.0).round() / 2000.0;
	//original calculation based on pure dynamic ipd
	let half_ipd = ipd_meters * 0.5;
	let depth = HEAD_TO_EYE_DEPTH_METERS;

	let left = HmdMatrix34_t {
		m: [
			[1.0, 0.0, 0.0],
			[-half_ipd, 0.0, 1.0],
			[0.0, 0.0, 0.0],
			[0.0, 1.0, depth],
		],
	};

	let right = HmdMatrix34_t {
		m: [
			[1.0, 0.0, 0.0],
			[half_ipd, 0.0, 1.0],
			[0.0, 0.0, 0.0],
			[0.0, 1.0, depth],
		],
	};

	host.SetDisplayEyeToHead(
		device_index,
		&left,
		&right,
	);

	info!(
		"[IPD-SYNC] Eye-to-Head submitted: \
		device={}, IPD={:.3}mm, \
		left_x={:.9}m, right_x={:.9}m, \
		depth={:.9}m",
		device_index,
		ipd_meters * 1000.0,
		-half_ipd,
		half_ipd,
		depth,
	);

	Ok(())
}



fn run_status_updater(
	container: PropertyContainerHandle_t,
	mut input: HmdInput,
	mode: Mode,
	device_index: u32,
	render_size: (u32, u32),
	stop: &AtomicBool,
) -> Result<()> {
	let mut vive = ViveDevice::open_first()?;
	vive.set_status_polling(true)?;
	let mut audio_keys = HmdAudioKeys::default();
	let mut last_ipd = 0;
	let mut last_status = Instant::now();
	// Real-time brightness: follow SteamVR's analog-gain slider (analogGain),
	// which the Video-settings brightness slider writes.
	let mut last_brightness = brightness_from_gain(ANALOG_GAIN.get());
	let mut last_nc = NOISE_CANCEL.get();
	let mut last_sound_boost = SOUND_BOOST.get();
	while !stop.load(Ordering::Relaxed) {
		let brightness = brightness_from_gain(ANALOG_GAIN.get());
		if brightness != last_brightness {
			last_brightness = brightness;
			if let Err(e) = vive.set_brightness(brightness) {
				warn!("brightness update failed: {e}");
			}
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
				if status.ipd != 0 && status.ipd != last_ipd {

					let ipd_meters = status.ipd_meters();

					info!("ipd changed: {}m", ipd_meters);

					// Update the reported physical IPD.
					set_properties(
						container,
					vec![Property::new(
						ETrackedDeviceProperty::Prop_UserIpdMeters_Float,
						PropertyValue::Float(ipd_meters),
					)],
					);
					// Keep the actual stereoscopic eye geometry in sync.
					if let Err(err) = update_eye_to_head(
						device_index,
						ipd_meters,
					) {
						warn!("[IPD-SYNC] Eye-to-Head update failed: {err}");
					} else {
						last_ipd = status.ipd;
					}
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
				nudge_compositor_remodeset(device_index, render_size);
				last_ipd = 0;
				last_sound_boost = SOUND_BOOST.get();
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
fn nudge_compositor_remodeset(device_index: u32, render_size: (u32, u32)) {
	let host = match get_interface::<IVRServerDriverHostVtable>(IVRServerDriverHost_Version) {
		Ok(host) => host,
		Err(err) => {
			warn!("remodeset nudge: driver host unavailable: {err}");
			return;
		}
	};
	// Per-eye render-target size, matching IVRDisplayComponent::GetRecommendedRenderTargetSize.
	let (width, height) = render_size;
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
		// New custom Hidden Area Mesh.
		set_hidden_area_meshes(container, &self.hidden_area_meshes);
		log_hmd_timing_properties(container, "after set_hmd_properties");
		if let Err(err) = ViveDevice::open_first().and_then(|vive| vive.set_panel_ready()) {
			warn!("failed to enable hmd panel: {err}");
		}

		self.status_updater_stop.store(false, Ordering::Relaxed);
		let stop = self.status_updater_stop.clone();
		let mode = self.mode;
		let render_size = self.render_size;
		let device_index = unObjectId;
		match thread::Builder::new()
			.name("vive-status".to_owned())
			.spawn(move || {
				if let Err(err) = HmdInput::new(container).and_then(|input| {
					run_status_updater(container, input, mode, device_index, render_size, &stop)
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
			if real.is_null() {
				return real;
			}
			#[cfg(windows)]
			if backend.eq_ignore_ascii_case("prototype") {
				return *self.direct_mode_009.get_or_init(|| {
					crate::driver::direct_mode_009::DirectMode009Prototype::wrap(real) as usize
				}) as *mut c_void;
			}
			*self
				.direct_mode
				.get_or_init(|| DirectModeAdapter::wrap(real) as usize) as *mut c_void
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
	mode: Mode,
	hidden_area_meshes: HiddenAreaMeshes,
	render_size: (u32, u32),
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
		direct_mode: OnceLock::new(),
		#[cfg(windows)]
		direct_mode_009: OnceLock::new(),
		mode: prepared.mode,
		status_updater_stop: Default::default(),
		hidden_area_meshes: prepared.hidden_area_meshes.clone(),
		render_size: prepared.render_size,
		status_updater_thread: Default::default(),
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

	info!(
		"[LDC-DIAG] Display mode: id={}, panel={}x{}, per-eye={}x{}, refresh={}Hz",
			mode.id,
			mode.width,
			mode.height,
			mode.width / 2,
			mode.height,
			mode.frame_rate,
	);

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
				e.set_config(lens_json)?;
				Ok(e)
			})
			.map(|v| Rc::new(v) as Rc<dyn LensClient>)
			.unwrap_or_else(|e| {
				fatal(format!("Lens distortion library is failed to load, HMD image most probaly will be distorted and unusable.\nError: {e}"));
				Rc::new(StubClient)
			})
	});

	let smart_mesh = if SMART_DISTORTION.get() {
		match lens.smart_mesh_points() {
			Ok(points) => match build_smart_distortion_mesh(lens.as_ref(), &points) {
				Ok(mesh) => {
					info!("HTC Smart Mesh built: vertices={}, triangles={}", mesh.vertices.len(), mesh.indices.len() / 3);
					if let Err(err) = compare_smart_distortion_mesh(lens.as_ref(), &mesh) {
						warn!("Smart Mesh compare failed: {err}");
					}
					for (eye, samples) in points.iter().enumerate() {
						use std::fmt::Write as _;
						let mut csv = String::from("u,v\n");
						for p in samples {
							let _ = writeln!(&mut csv, "{:.9},{:.9}", p[0], p[1]);
						}
						let filename = std::env::temp_dir().join(format!("vp2_smart_mesh_eye{eye}.csv"));
						if let Err(err) = std::fs::write(&filename, csv) {
							warn!("Smart Mesh export failed: {err}");
						}
					}
					Some(mesh)
				}
				Err(err) => { warn!("Smart Mesh build failed: {err}"); None }
			},
			Err(err) => { warn!("Smart Mesh unavailable: {err}; using exact distortion"); None }
		}
	} else {
		None
	};
	let hidden_area_meshes = build_hidden_area_meshes(lens.as_ref());
	let render_size = recommended_render_size(lens.as_ref(), mode);
	info!("HTC Smart Distortion active: {}", smart_mesh.is_some());
	let display = create_display(lens, mode, smart_mesh, render_size);
	PREPARED_HMD
		.set(PreparedHmd { display, mode, hidden_area_meshes, render_size })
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
