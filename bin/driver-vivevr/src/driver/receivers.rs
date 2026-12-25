use std::collections::BTreeMap;

use openvr::{ETrackedDeviceProperty, PropertyContainerHandle_t};

use crate::settings::{set_properties, Property, PropertyValue};

pub fn format_dongle_descriptions(records: &[(String, u32)]) -> String {
	let mut by_serial: BTreeMap<String, u32> = BTreeMap::new();
	for (serial, product_type) in records {
		if serial.is_empty() {
			continue;
		}
		by_serial.entry(serial.clone()).or_insert(*product_type);
	}
	by_serial
		.into_iter()
		.map(|(serial, ptype)| format!("{serial},0,{ptype},0"))
		.collect::<Vec<_>>()
		.join(";")
}

#[cfg(windows)]
fn enumerate_watchman_dongles() -> Vec<(String, u32)> {
	use windows::core::{GUID, PCWSTR};
	use windows::Win32::Devices::DeviceAndDriverInstallation::{
		SetupDiDestroyDeviceInfoList, SetupDiEnumDeviceInfo, SetupDiEnumDeviceInterfaces,
		SetupDiGetClassDevsW, SetupDiGetDeviceInstanceIdW, DIGCF_DEVICEINTERFACE, DIGCF_PRESENT,
		HDEVINFO, SP_DEVICE_INTERFACE_DATA, SP_DEVINFO_DATA,
	};

	let usb_device_guid = GUID {
		data1: 0xa5dcbf10,
		data2: 0x6530,
		data3: 0x11d2,
		data4: [0x90, 0x1f, 0x00, 0xc0, 0x4f, 0xb9, 0x51, 0xed],
	};

	struct DevInfoSet(HDEVINFO);
	impl Drop for DevInfoSet {
		fn drop(&mut self) {
			unsafe {
				let _ = SetupDiDestroyDeviceInfoList(self.0);
			}
		}
	}

	let mut out = Vec::new();
	unsafe {
		let Ok(raw_set) = SetupDiGetClassDevsW(
			Some(&usb_device_guid),
			PCWSTR::null(),
			None,
			DIGCF_PRESENT | DIGCF_DEVICEINTERFACE,
		) else {
			return out;
		};
		let set = DevInfoSet(raw_set);
		let mut member_index = 0u32;
		loop {
			let mut iface: SP_DEVICE_INTERFACE_DATA = std::mem::zeroed();
			iface.cbSize = std::mem::size_of::<SP_DEVICE_INTERFACE_DATA>() as u32;
			if SetupDiEnumDeviceInterfaces(set.0, None, &usb_device_guid, member_index, &mut iface)
				.is_err()
			{
				break;
			}

			let mut devinfo: SP_DEVINFO_DATA = std::mem::zeroed();
			devinfo.cbSize = std::mem::size_of::<SP_DEVINFO_DATA>() as u32;
			if SetupDiEnumDeviceInfo(set.0, member_index, &mut devinfo).is_err() {
				member_index += 1;
				continue;
			}
			member_index += 1;

			let mut buf = [0u16; 512];
			if SetupDiGetDeviceInstanceIdW(set.0, &devinfo, Some(buf.as_mut_slice()), None).is_err()
			{
				continue;
			}
			let end = buf.iter().position(|&c| c == 0).unwrap_or(buf.len());
			let Ok(inst) = String::from_utf16(&buf[..end]) else {
				continue;
			};
			let upper = inst.to_ascii_uppercase();
			if !upper.starts_with("USB\\") {
				continue;
			}
			let product_type = if upper.contains("VID_28DE&PID_2101") {
				1u32
			} else if upper.contains("VID_28DE&PID_2102") {
				2u32
			} else {
				continue;
			};
			let Some(serial) = inst.rsplit('\\').next() else {
				continue;
			};
			let serial = serial.trim();
			if !serial.is_empty() {
				out.push((serial.to_owned(), product_type));
			}
		}
	}
	out
}

// Stock driver_lighthouse fills HMD Prop_AllWirelessDongleDescriptions_String from 0x2101/0x2102 HID
// dongles; openhouse hides those dongles from stock HID and never writes prop 1008, so vrmonitor
// reports 0 receivers and raises IssuesWithTwoDongles. Populate it from USB device instance serials
// via SetupAPI only (never open/read receiver HID, which would compete with openhouse radio reads).
pub fn refresh_wireless_dongle_prop(
	container: PropertyContainerHandle_t,
	last_logged: &mut String,
) {
	#[cfg(windows)]
	{
		let value = format_dongle_descriptions(&enumerate_watchman_dongles());
		set_properties(
			container,
			vec![Property::new(
				ETrackedDeviceProperty::Prop_AllWirelessDongleDescriptions_String,
				PropertyValue::string(&value),
			)],
		);
		if &value != last_logged {
			tracing::info!("set Prop_AllWirelessDongleDescriptions_String on HMD: {value:?}");
			*last_logged = value;
		}
	}
	#[cfg(not(windows))]
	{
		let _ = (container, last_logged);
	}
}

#[cfg(test)]
mod tests {
	use super::*;

	#[test]
	fn formats_sorted_deduped_four_field_records() {
		let records = vec![
			("BBB".to_string(), 1u32),
			("AAA".to_string(), 1u32),
			("BBB".to_string(), 2u32),
		];
		assert_eq!(format_dongle_descriptions(&records), "AAA,0,1,0;BBB,0,1,0");
	}

	#[test]
	fn skips_empty_serials_and_handles_empty() {
		assert_eq!(format_dongle_descriptions(&[]), "");
		assert_eq!(format_dongle_descriptions(&[("".to_string(), 1)]), "");
	}
}
