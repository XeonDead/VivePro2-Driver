#pragma once
// SPDX-License-Identifier: BSL-1.0 (Monado-derived rolling-scanout ATW blend formula)
// Monado copyright notices for derived concepts/formulas:
// Copyright 2021-2022, Collabora Ltd. (distortion.comp — (1-s)*begin + s*end blend)
// Copyright 2019-2026, Collabora, Ltd. (comp_renderer.c — begin/end scanout pose horizons)
// Copyright 2024-2026, NVIDIA CORPORATION. (comp_renderer.c)
// Copyright 2020-2021, Collabora, Ltd. and Copyright 2025, Beyley Cardellio (vive_common.c scanout ratio)
// Full Boost Software License 1.0 text: LICENSES/BSL-1.0.txt in repository root.
// Platform-independent rolling-scanout ATW constant-buffer packing (Monado-style
// homogeneous blend between scanout-begin and scanout-end ATW matrices).
// Pure C++17: no Windows, D3D, or OpenVR headers.

#include <cmath>

namespace vp2core {

// AtwCB float layout (8 x float4 = 32 floats = 128 bytes):
//   [0..15]  gM0,gM1,gM2,gM3 rows 0..3 of scanout-begin ATW matrix
//   [16..19] gM4: x=zNdc, y=atw enable flag, z/w unused
//   [20..23] gD0 = (end row 0 - begin row 0)
//   [24..27] gD1 = (end row 1 - begin row 1)
//   [28..31] gD3 = (end row 3 - begin row 3)
// In the shader, for row position fraction s in [0,1], q_row = dot(gM_row, v) + s*dot(gD_row, v)
// equals (1-s)*dot(M_begin_row, v) + s*dot(M_end_row, v) (homogeneous blend before w divide).
inline double effective_scanout_span_seconds(double spanMs) {
	if (!std::isfinite(spanMs) || spanMs <= 0.0) return 0.0;
	const double cappedMs = spanMs > 20.0 ? 20.0 : spanMs;
	return cappedMs * 0.001;
}

inline void pack_atw_scanout_cb(const float begin20[20], const float end20[20], float out32[32]) {
	for (int i = 0; i < 20; ++i) out32[i] = begin20[i];
	const int beginRowOffsets[3] = {0, 4, 12};
	for (int r = 0; r < 3; ++r) {
		const int src = beginRowOffsets[r];
		const int dst = 20 + r * 4;
		for (int c = 0; c < 4; ++c) {
			out32[dst + c] = end20 ? (end20[src + c] - begin20[src + c]) : 0.0f;
		}
	}
}

} // namespace vp2core
