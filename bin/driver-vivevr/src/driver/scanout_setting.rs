// Pure scanout span setting resolution shared by self_009_liquidvr and host-testable unit tests.
// Scanout ratio concept reference: Monado vive_variant_scanout_info (vive_common.c), BSL-1.0
// (Copyright 2020-2021, Collabora, Ltd.; Copyright 2025, Beyley Cardellio; LICENSES/BSL-1.0.txt).
// Mode scanout durations themselves were independently measured from VP2 EDIDs on 2026-12-23.

pub fn resolve_atw_scanout_span_ms(setting_ms: f32, mode_scanout_time_s: f32) -> f32 {
	if !setting_ms.is_finite() || setting_ms == 0.0 {
		return 0.0;
	}
	if setting_ms > 0.0 {
		return setting_ms.min(20.0);
	}
	if !mode_scanout_time_s.is_finite() || mode_scanout_time_s <= 0.0 {
		return 0.0;
	}
	(mode_scanout_time_s * 1000.0).min(20.0)
}

#[cfg(test)]
mod tests {
	use super::resolve_atw_scanout_span_ms;

	#[test]
	fn explicit_positive_clamped_to_twenty() {
		assert_eq!(resolve_atw_scanout_span_ms(4.0, 0.007923834), 4.0);
		assert_eq!(resolve_atw_scanout_span_ms(50.0, 0.007923834), 20.0);
	}

	#[test]
	fn zero_and_nonfinite_disable() {
		assert_eq!(resolve_atw_scanout_span_ms(0.0, 0.007923834), 0.0);
		assert_eq!(resolve_atw_scanout_span_ms(f32::NAN, 0.007923834), 0.0);
		assert_eq!(resolve_atw_scanout_span_ms(f32::INFINITY, 0.007923834), 0.0);
	}

	#[test]
	fn negative_uses_per_mode_edid_scanout_span() {
		assert!((resolve_atw_scanout_span_ms(-1.0, 0.007923834) - 7.923834).abs() < 1e-5);
		assert!((resolve_atw_scanout_span_ms(-1.0, 0.007220988) - 7.220988).abs() < 1e-5);
		assert!((resolve_atw_scanout_span_ms(-1.0, 0.010976780) - 10.97678).abs() < 1e-4);
		assert_eq!(resolve_atw_scanout_span_ms(-1.0, 0.0), 0.0);
	}
}
