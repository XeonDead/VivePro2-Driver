use std::ffi::c_void;
use std::{marker::PhantomData, os::raw::c_char};

use cppvtbl::VtableRef;
use once_cell::sync::Lazy;
use openvr::{
	k_unBoolPropertyTag, k_unFloatPropertyTag, k_unHiddenAreaPropertyTag, k_unInt32PropertyTag,
	k_unStringPropertyTag, EPropertyWriteType, ETrackedDeviceProperty, ETrackedPropertyError,
	IVRDriverInputVtable, IVRDriverInput_Version, IVRProperties, IVRPropertiesVtable,
	IVRProperties_Version, PropertyWrite_t,
};
use tracing::{error, warn};

use crate::driver_context::get_interface;
use crate::openvr::{EVRSettingsError, IVRSettings, IVRSettingsVtable, IVRSettings_Version};
use crate::{Error, Result};

#[derive(Debug)]
pub struct Setting<T>(*const c_char, *const c_char, PhantomData<T>);
impl<T> Setting<T> {
	pub const fn unsafe_new(section: *const c_char, name: *const c_char) -> Self {
		Self(section, name, PhantomData)
	}
}
macro_rules! impl_setting {
	($ty:ty, $get_meth:ident, $set_meth:ident, $default:expr) => {
		#[allow(dead_code)]
		impl Setting<$ty> {
			pub fn get(&self) -> $ty {
				let mut err = EVRSettingsError::VRSettingsError_None;
				let v = SETTINGS.$get_meth(self.0, self.1, &mut err);
				if err != EVRSettingsError::VRSettingsError_None {
					error!("failed: {:?}", err);
					return $default;
				}
				v
			}
			pub fn get_or(&self, default: $ty) -> $ty {
				let mut err = EVRSettingsError::VRSettingsError_None;
				let v = SETTINGS.$get_meth(self.0, self.1, &mut err);
				if err != EVRSettingsError::VRSettingsError_None {
					return default;
				}
				v
			}
			pub fn set(&self, value: $ty) {
				let mut err = EVRSettingsError::VRSettingsError_None;
				SETTINGS.$set_meth(self.0, self.1, value, &mut err);
				if err != EVRSettingsError::VRSettingsError_None {
					error!("failed: {:?}", err);
				}
			}
		}
	};
}
impl_setting!(i32, GetInt32, SetInt32, 0);
impl_setting!(bool, GetBool, SetBool, false);
impl_setting!(f32, GetFloat, SetFloat, 0.0);

const STRING_SIZE: usize = 65535;
impl Setting<String> {
	pub fn get(&self) -> String {
		let err = || -> Result<String> {
			let mut err = EVRSettingsError::VRSettingsError_None;
			let mut buf = vec![0u8; STRING_SIZE];
			SETTINGS.GetString(
				self.0,
				self.1,
				buf.as_mut_ptr().cast(),
				STRING_SIZE as u32,
				&mut err,
			);

			if err == EVRSettingsError::VRSettingsError_None {
				buf.truncate(buf.iter().position(|&c| c == 0).unwrap_or(buf.len()));

				return String::from_utf8(buf)
					.map_err(|_| Error::Internal("setting value is not utf-8"));
			};
			Err(Error::Internal("failed to get string"))
		};
		match err() {
			Ok(v) => v,
			Err(err) => {
				error!("failed: {}", err);
				"".to_owned()
			}
		}
	}
}

#[macro_export]
macro_rules! setting {
	($section:expr, $name:expr) => {
		$crate::settings::Setting::unsafe_new(
			::real_c_string::real_c_string!($section),
			::real_c_string::real_c_string!($name),
		)
	};
}

pub static SETTINGS: Lazy<&'static VtableRef<IVRSettingsVtable>> =
	Lazy::new(|| get_interface(IVRSettings_Version).expect("there should be settings interface"));

#[derive(Clone)]
pub enum PropertyValue {
	Float(f32),
	FloatArray(Vec<f32>),
	Bool(bool),
	HiddenAreaMesh(Vec<[f32; 2]>),
	Int32(i32),
	String(Vec<u8>),
}
impl PropertyValue {
	pub fn string(s: &str) -> Self {
		let mut bytes = s.as_bytes().to_vec();
		bytes.push(0);
		Self::String(bytes)
	}
	fn tag(&self) -> u32 {
		match self {
			Self::Float(_) | Self::FloatArray(_) => k_unFloatPropertyTag,
			Self::Bool(_) => k_unBoolPropertyTag,
			Self::HiddenAreaMesh(_) => k_unHiddenAreaPropertyTag,
			Self::Int32(_) => k_unInt32PropertyTag,
			Self::String(_) => k_unStringPropertyTag,
		}
	}
	fn size(&self) -> u32 {
		match self {
			PropertyValue::Float(_) => 4,
			PropertyValue::FloatArray(v) => 4 * v.len() as u32,
			PropertyValue::Bool(_) => 1,
			PropertyValue::HiddenAreaMesh(v) => 8 * v.len() as u32,
			PropertyValue::Int32(_) => 4,
			PropertyValue::String(v) => v.len() as u32,
		}
	}
	fn buf(&mut self) -> *mut c_void {
		match self {
			PropertyValue::Float(f) => (f as *mut f32).cast(),
			PropertyValue::FloatArray(f) => f.as_mut_ptr().cast(),
			PropertyValue::Bool(v) => (v as *mut bool).cast(),
			PropertyValue::HiddenAreaMesh(v) => v.as_mut_ptr().cast(),
			PropertyValue::Int32(v) => (v as *mut i32).cast(),
			PropertyValue::String(v) => v.as_mut_ptr().cast(),
		}
	}
}
#[derive(Clone)]
pub struct Property {
	name: ETrackedDeviceProperty,
	value: PropertyValue,
}
impl Property {
	pub fn new(name: ETrackedDeviceProperty, value: PropertyValue) -> Self {
		Self { name, value }
	}
}
pub fn set_properties(container: u64, mut props: Vec<Property>) {
	let mut batch = Vec::with_capacity(props.len());
	for prop in props.iter_mut() {
		batch.push(PropertyWrite_t {
			writeType: EPropertyWriteType::PropertyWrite_Set,
			prop: prop.name,
			unTag: prop.value.tag(),
			unBufferSize: prop.value.size(),
			pvBuffer: prop.value.buf(),

			eError: ETrackedPropertyError::TrackedProp_Success,
			eSetError: ETrackedPropertyError::TrackedProp_Success,
		});
	}
	let error = PROPERTIES.WritePropertyBatch(container, batch.as_mut_ptr(), batch.len() as u32);
	if error != ETrackedPropertyError::TrackedProp_Success {
		warn!("failed to write properties to {container}: {error:?}");
	}
	for write in &batch {
		if write.eSetError != ETrackedPropertyError::TrackedProp_Success {
			warn!("failed to set {:?}: {:?}", write.prop, write.eSetError);
		}
	}
}

pub static PROPERTIES: Lazy<&'static VtableRef<IVRPropertiesVtable>> = Lazy::new(|| {
	get_interface(IVRProperties_Version).expect("there should be properties interface")
});
pub static DRIVER_INPUT: Lazy<&'static VtableRef<IVRDriverInputVtable>> = Lazy::new(|| {
	get_interface(IVRDriverInput_Version).expect("there should be driver input interface")
});

#[cfg(test)]
mod tests {
	use super::*;

	#[test]
	fn hidden_area_mesh_property_serializes_vertices_with_tag_30() {
		let vertices = vec![[0.25f32, 0.75f32], [1.0, 0.0]];
		let expected_ptr = vertices.as_ptr();
		let mut value = PropertyValue::HiddenAreaMesh(vertices);
		assert_eq!(value.tag(), k_unHiddenAreaPropertyTag);
		assert_eq!(value.size(), 16);
		assert_eq!(value.buf(), expected_ptr.cast_mut().cast());
	}

	#[test]
	fn string_property_is_nul_terminated_with_string_tag() {
		let mut value = PropertyValue::string("AAA,0,1,0;BBB,0,1,0");
		assert_eq!(value.tag(), k_unStringPropertyTag);
		assert_eq!(value.size(), 20);
		let bytes =
			unsafe { std::slice::from_raw_parts(value.buf() as *const u8, value.size() as usize) };
		assert_eq!(bytes.last(), Some(&0));
		assert_eq!(&bytes[..bytes.len() - 1], b"AAA,0,1,0;BBB,0,1,0");
	}
}
