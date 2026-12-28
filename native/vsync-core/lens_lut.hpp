#pragma once
// SPDX-License-Identifier: BSL-1.0
// Monado copyright notices for derived LUT mapping and grid convention:
// Copyright 2021-2022, Collabora Ltd. (src/xrt/auxiliary/render/shaders/distortion.comp, Jakob Bornecrantz)
// Copyright 2019-2026, Collabora, Ltd. (src/xrt/auxiliary/render/render_distortion.c, Jakob Bornecrantz)
// Full Boost Software License 1.0 text: LICENSES/BSL-1.0.txt in repository root.
// Pure C++17: no Windows, D3D, or OpenVR headers.

namespace vp2core {

// Logical UV u in [0,1] over a LUT whose texel i stores values sampled at u = i/(dim-1).
// D3D linear sampling places texel i's center at texture UV (i+0.5)/dim, so map logical u to
// (u*(dim-1) + 0.5)/dim = u*(dim-1)/dim + 1/(2*dim) — Monado's STRETCH + OFFSET formula.
inline float lut_logical_uv_to_texture_uv(float u, float dim) {
	if (dim <= 1.0f) return 0.5f;
	return u * ((dim - 1.0f) / dim) + (0.5f / dim);
}

} // namespace vp2core
