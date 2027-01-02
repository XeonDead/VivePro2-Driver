#[cfg(not(windows))]
#[path = "hmd_audio/unix.rs"]
mod platform;
#[cfg(windows)]
#[path = "hmd_audio/windows.rs"]
mod platform;

pub use platform::HmdAudioKeys;
#[cfg(windows)]
pub use platform::default_audio_device_ids;
#[cfg(not(windows))]
pub fn default_audio_device_ids() -> (Option<String>, Option<String>) {
	(None, None)
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct HmdAudioSettings {
	pub volume: u8,
	pub mic_muted: bool,
	pub volume_limit: bool,
	pub volume_limit_percent: u8,
}

impl HmdAudioSettings {
	pub fn capped_volume(self) -> u8 {
		if self.volume_limit {
			self.volume.min(self.volume_limit_percent)
		} else {
			self.volume
		}
	}

	pub fn cap(self) -> u8 {
		if self.volume_limit {
			self.volume_limit_percent
		} else {
			100
		}
	}
}

#[derive(Clone, Copy, Debug, Default)]
pub struct HmdAudioUpdate {
	pub volume: Option<u8>,
	pub mic_muted: Option<bool>,
}
