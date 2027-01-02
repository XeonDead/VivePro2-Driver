use std::{
	ptr,
	time::{Duration, Instant},
};

use tracing::{info, warn};
use vive_hid::HmdStatus;
use windows::{
	core::{PCWSTR, PWSTR},
	Win32::{
		Devices::FunctionDiscovery::PKEY_Device_FriendlyName,
		Media::Audio::{
			eCapture, eRender, EDataFlow, IMMDevice, IMMDeviceEnumerator, MMDeviceEnumerator,
			DEVICE_STATE_ACTIVE,
		},
		System::Com::{
			CoCreateInstance, CoInitializeEx, CoTaskMemFree, CoUninitialize,
			StructuredStorage::{PropVariantClear, PROPVARIANT},
			CLSCTX_ALL, COINIT_APARTMENTTHREADED, STGM_READ,
		},
	},
};

use super::{HmdAudioSettings, HmdAudioUpdate};
use crate::{Error, Result};

const REPEAT_DELAY: Duration = Duration::from_millis(500);
const REPEAT_INTERVAL: Duration = Duration::from_millis(150);

fn win<T>(result: windows::core::Result<T>) -> Result<T> {
	result.map_err(|error| std::io::Error::other(error).into())
}

struct ComGuard;
impl Drop for ComGuard {
	fn drop(&mut self) {
		unsafe { CoUninitialize() };
	}
}

struct HmdAudio {
	playback: windows::Win32::Media::Audio::Endpoints::IAudioEndpointVolume,
	capture: Option<windows::Win32::Media::Audio::Endpoints::IAudioEndpointVolume>,
	_com: ComGuard,
}

fn friendly_name(device: &IMMDevice) -> Result<String> {
	unsafe {
		let store = win(device.OpenPropertyStore(STGM_READ))?;
		let mut value = win(store.GetValue(&PKEY_Device_FriendlyName))?;
		let name = propvariant_string(&mut value);
		let _ = PropVariantClear(&mut value);
		name
	}
}

unsafe fn propvariant_string(value: &mut PROPVARIANT) -> Result<String> {
	let pointer: PWSTR = unsafe { value.Anonymous.Anonymous.Anonymous.pwszVal };
	if pointer.is_null() {
		return Ok(String::new());
	}
	unsafe { PCWSTR(pointer.0).to_string() }.map_err(|error| std::io::Error::other(error).into())
}

fn is_vive(name: &str) -> bool {
	let name = name.to_lowercase();
	name.contains("vive pro") || (name.contains("vive") && name.contains("headphones"))
}

fn endpoint(
	enumerator: &IMMDeviceEnumerator,
	flow: EDataFlow,
) -> Result<Option<windows::Win32::Media::Audio::Endpoints::IAudioEndpointVolume>> {
	unsafe {
		if let Some(device) = find_vive_device(enumerator, flow)? {
			return Ok(Some(win(device.Activate(CLSCTX_ALL, None))?));
		}
	}
	Ok(None)
}

fn find_vive_device(enumerator: &IMMDeviceEnumerator, flow: EDataFlow) -> Result<Option<IMMDevice>> {
	unsafe {
		let devices = win(enumerator.EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE))?;
		for index in 0..win(devices.GetCount())? {
			let device = win(devices.Item(index))?;
			if is_vive(&friendly_name(&device)?) {
				return Ok(Some(device));
			}
		}
	}
	Ok(None)
}

fn endpoint_id(device: &IMMDevice) -> Result<String> {
	unsafe {
		let id = win(device.GetId())?;
		let text = id.to_string().map_err(|error| std::io::Error::other(error));
		CoTaskMemFree(Some(id.0.cast()));
		Ok(text?)
	}
}

/// Returns OpenVR-format WASAPI endpoint IDs for the headset's playback and capture
/// endpoints. The driver publishes these as properties 2300/2301 so SteamVR routes
/// audio to the headset automatically (matching HTC's driver_viveVR behaviour).
pub fn default_audio_device_ids() -> (Option<String>, Option<String>) {
	unsafe {
		if win(CoInitializeEx(None, COINIT_APARTMENTTHREADED).ok()).is_err() {
			return (None, None);
		}
		let _com = ComGuard;
		let result = (|| -> Result<(Option<String>, Option<String>)> {
			let enumerator: IMMDeviceEnumerator =
				win(CoCreateInstance(&MMDeviceEnumerator, None, CLSCTX_ALL))?;
			let playback = find_vive_device(&enumerator, eRender)?
				.map(|device| endpoint_id(&device))
				.transpose()?;
			let capture = find_vive_device(&enumerator, eCapture)?
				.map(|device| endpoint_id(&device))
				.transpose()?;
			Ok((playback, capture))
		})();
		match result {
			Ok(ids) => ids,
			Err(error) => {
				warn!("failed to enumerate HMD audio endpoint IDs: {error}");
				(None, None)
			}
		}
	}
}

impl HmdAudio {
	fn open() -> Result<Self> {
		unsafe {
			win(CoInitializeEx(None, COINIT_APARTMENTTHREADED).ok())?;
			let com = ComGuard;
			let enumerator: IMMDeviceEnumerator =
				win(CoCreateInstance(&MMDeviceEnumerator, None, CLSCTX_ALL))?;
			let playback = endpoint(&enumerator, eRender)?.ok_or(Error::Internal(
				"Vive Pro 2 audio render endpoint not found",
			))?;
			let capture = endpoint(&enumerator, eCapture).ok().flatten();
			Ok(Self {
				playback,
				capture,
				_com: com,
			})
		}
	}

	fn set_volume(&self, percent: u8) -> Result<()> {
		unsafe {
			win(self
				.playback
				.SetMasterVolumeLevelScalar(percent.min(100) as f32 / 100.0, ptr::null()))
		}
	}

	fn step_volume(&self, delta: i64, cap: u8) -> Result<u8> {
		unsafe {
			let current = win(self.playback.GetMasterVolumeLevelScalar())?;
			let volume = (current * 100.0 + delta as f32).clamp(0.0, cap.min(100) as f32);
			win(self
				.playback
				.SetMasterVolumeLevelScalar(volume / 100.0, ptr::null()))?;
			Ok(volume.round() as u8)
		}
	}

	fn set_mic_muted(&self, muted: bool) -> Result<()> {
		if let Some(capture) = &self.capture {
			unsafe { win(capture.SetMute(muted, ptr::null()))? };
		}
		Ok(())
	}
}

#[derive(Default)]
pub struct HmdAudioKeys {
	audio: Option<HmdAudio>,
	repeat_at: Option<Instant>,
	applied: Option<HmdAudioSettings>,
	volume_up: bool,
	volume_down: bool,
	mute_mic: bool,
}

impl HmdAudioKeys {
	pub fn update(&mut self, buttons: HmdStatus, settings: HmdAudioSettings) -> HmdAudioUpdate {
		let mut update = HmdAudioUpdate::default();
		if self.applied != Some(settings) {
			let volume = settings.capped_volume();
			let muted = settings.mic_muted;
			self.with_audio(|audio| {
				audio.set_volume(volume)?;
				audio.set_mic_muted(muted)
			});
			self.applied = Some(settings);
		}

		let now = Instant::now();
		let delta = buttons.volume_up as i64 - buttons.volume_down as i64;
		let changed =
			buttons.volume_up != self.volume_up || buttons.volume_down != self.volume_down;
		if delta == 0 {
			self.repeat_at = None;
		} else if changed {
			update.volume = self.step_volume(delta, settings.cap());
			self.repeat_at = Some(now + REPEAT_DELAY);
		} else if self.repeat_at.is_some_and(|at| now >= at) {
			update.volume = self.step_volume(delta, settings.cap());
			self.repeat_at = Some(now + REPEAT_INTERVAL);
		}
		if let Some(volume) = update.volume {
			if let Some(applied) = &mut self.applied {
				applied.volume = volume;
			}
		}
		self.volume_up = buttons.volume_up;
		self.volume_down = buttons.volume_down;
		if buttons.mute_mic && !self.mute_mic {
			let muted = !self.applied.unwrap_or(settings).mic_muted;
			self.with_audio(|audio| audio.set_mic_muted(muted));
			if let Some(applied) = &mut self.applied {
				applied.mic_muted = muted;
			}
			update.mic_muted = Some(muted);
			info!("hmd mic muted: {muted}");
		}
		self.mute_mic = buttons.mute_mic;
		update
	}

	fn with_audio<T>(&mut self, f: impl FnOnce(&HmdAudio) -> Result<T>) -> Option<T> {
		if self.audio.is_none() {
			match HmdAudio::open() {
				Ok(audio) => self.audio = Some(audio),
				Err(err) => {
					warn!("hmd audio is unavailable: {err}");
					return None;
				}
			}
		}
		let result = f(self.audio.as_ref()?);
		match result {
			Ok(value) => Some(value),
			Err(err) => {
				warn!("hmd audio control failed: {err}");
				self.audio = None;
				None
			}
		}
	}

	fn step_volume(&mut self, delta: i64, cap: u8) -> Option<u8> {
		let volume = self.with_audio(|audio| audio.step_volume(delta, cap));
		if let Some(volume) = volume {
			info!("hmd volume: {volume}%");
		}
		volume
	}
}
