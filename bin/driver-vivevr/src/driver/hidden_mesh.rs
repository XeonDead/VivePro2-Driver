use std::f64::consts::TAU;

use lens_distortion::{Eye, LensClient};

type Point = [f64; 2];

const CENTER: Point = [0.5, 0.5];
const EPSILON: f64 = 1e-10;
const BOUNDARY_SAMPLES: usize = 256;
const COARSE_STEPS: usize = 48;
const BISECT_ITERS: usize = 12;
const EDGE_MARGIN_UV: f64 = 1.0 / 2448.0;

#[derive(Debug, Clone, Default, PartialEq)]
pub struct EyeVisibilityMeshes {
	pub hidden: Vec<[f32; 2]>,
	pub visible: Vec<[f32; 2]>,
	pub line_loop: Vec<[f32; 2]>,
}

fn sub(a: Point, b: Point) -> Point {
	[a[0] - b[0], a[1] - b[1]]
}

fn cross(a: Point, b: Point) -> f64 {
	a[0] * b[1] - a[1] * b[0]
}

fn angle(p: Point) -> f64 {
	let d = sub(p, CENTER);
	d[1].atan2(d[0]).rem_euclid(TAU)
}

fn point_on_ray(direction: Point, distance: f64) -> Point {
	[
		(CENTER[0] + direction[0] * distance).clamp(0.0, 1.0),
		(CENTER[1] + direction[1] * distance).clamp(0.0, 1.0),
	]
}

fn intersect_boundary(direction: Point, boundary: &[Point]) -> Option<f64> {
	let mut nearest = f64::INFINITY;

	for i in 0..boundary.len() {
		let a = boundary[i];
		let b = boundary[(i + 1) % boundary.len()];
		let edge = sub(b, a);
		let offset = sub(a, CENTER);
		let denominator = cross(direction, edge);

		if denominator.abs() < EPSILON {
			continue;
		}

		let t = cross(offset, edge) / denominator;
		let u = cross(offset, direction) / denominator;

		if t >= 0.0 && (-EPSILON..=1.0 + EPSILON).contains(&u) {
			nearest = nearest.min(t);
		}
	}

	nearest.is_finite().then_some(nearest)
}

fn push_triangle(output: &mut Vec<[f32; 2]>, a: Point, b: Point, c: Point) {
	let area = cross(sub(b, a), sub(c, a));

	if area.abs() < EPSILON {
		return;
	}

	let vertices = if area > 0.0 { [a, b, c] } else { [a, c, b] };

	output.extend(vertices.iter().map(|p| [p[0] as f32, p[1] as f32]));
}

fn distort_input_uv(u: f64, v: f64, inverse: bool) -> [f32; 2] {
	let input_v = if inverse { 1.0 - v } else { v };
	[u as f32, input_v as f32]
}

fn distort_valid_in_uv_space(
	lens: &dyn LensClient,
	eye: Eye,
	inverse: bool,
	u: f64,
	v: f64,
) -> bool {
	let Ok(out) = lens.distort(eye, distort_input_uv(u, v, inverse)) else {
		return false;
	};

	[out.red, out.green, out.blue]
		.iter()
		.flatten()
		.all(|c| c.is_finite() && (0.0..=1.0).contains(c))
}

pub fn visibility_boundary(lens: &dyn LensClient, eye: Eye, inverse: bool) -> Vec<[f32; 2]> {
	trace_visibility_boundary(|u, v| distort_valid_in_uv_space(lens, eye, inverse, u, v))
}

/// Traces the contour enclosing valid UV points in ComputeDistortion input
/// space, marching outward from the center and bisecting the edge crossing.
fn trace_visibility_boundary(valid: impl Fn(f64, f64) -> bool) -> Vec<[f32; 2]> {
	if !valid(CENTER[0], CENTER[1]) {
		return Vec::new();
	}

	let mut points = Vec::with_capacity(BOUNDARY_SAMPLES);
	for i in 0..BOUNDARY_SAMPLES {
		let theta = TAU * i as f64 / BOUNDARY_SAMPLES as f64;
		let direction = [theta.cos(), theta.sin()];
		let outer_distance = 0.5 / direction[0].abs().max(direction[1].abs());

		let mut last_ok = 0.0;
		let mut first_bad = None;
		for step in 1..=COARSE_STEPS {
			let r = outer_distance * step as f64 / COARSE_STEPS as f64;
			if valid(CENTER[0] + direction[0] * r, CENTER[1] + direction[1] * r) {
				last_ok = r;
			} else {
				first_bad = Some(r);
				break;
			}
		}

		let distance = match first_bad {
			Some(hi) => {
				let mut lo = last_ok;
				let mut hi = hi;
				for _ in 0..BISECT_ITERS {
					let mid = (lo + hi) * 0.5;
					if valid(
						CENTER[0] + direction[0] * mid,
						CENTER[1] + direction[1] * mid,
					) {
						lo = mid;
					} else {
						hi = mid;
					}
				}
				(lo - EDGE_MARGIN_UV).max(0.0)
			}
			None => outer_distance,
		};

		let point = point_on_ray(direction, distance);
		points.push([point[0] as f32, point[1] as f32]);
	}

	points
}

/// Radial fan triangulation from [0.5, 0.5]; boundary must be star-shaped
/// around that center and lie inside [0, 1]^2.
pub fn triangulate_visibility(boundary: &[[f32; 2]]) -> EyeVisibilityMeshes {
	if boundary.len() < 3 {
		return EyeVisibilityMeshes::default();
	}

	if boundary
		.iter()
		.flatten()
		.any(|v| !v.is_finite() || !(0.0..=1.0).contains(v))
	{
		return EyeVisibilityMeshes::default();
	}

	let boundary: Vec<Point> = boundary
		.iter()
		.map(|p| [p[0] as f64, p[1] as f64])
		.collect();

	let corners: [Point; 4] = [[0.0, 0.0], [1.0, 0.0], [1.0, 1.0], [0.0, 1.0]];

	let mut angles: Vec<f64> = boundary
		.iter()
		.chain(corners.iter())
		.map(|&p| angle(p))
		.collect();

	angles.sort_by(f64::total_cmp);
	angles.dedup_by(|a, b| (*a - *b).abs() < EPSILON);

	let mut rings = Vec::with_capacity(angles.len());

	for theta in angles {
		let direction = [theta.cos(), theta.sin()];
		let outer_distance = 0.5 / direction[0].abs().max(direction[1].abs());

		let Some(inner_distance) = intersect_boundary(direction, &boundary) else {
			return EyeVisibilityMeshes::default();
		};

		if inner_distance <= EPSILON {
			return EyeVisibilityMeshes::default();
		}

		let inner = point_on_ray(direction, inner_distance.min(outer_distance));
		let outer = point_on_ray(direction, outer_distance);
		rings.push((inner, outer));
	}

	let mut meshes = EyeVisibilityMeshes {
		hidden: Vec::with_capacity(rings.len() * 6),
		visible: Vec::with_capacity(rings.len() * 3),
		line_loop: Vec::with_capacity(rings.len()),
	};

	for i in 0..rings.len() {
		let (inner_a, outer_a) = rings[i];
		let (inner_b, outer_b) = rings[(i + 1) % rings.len()];

		push_triangle(&mut meshes.hidden, inner_a, outer_a, outer_b);
		push_triangle(&mut meshes.hidden, inner_a, outer_b, inner_b);
		push_triangle(&mut meshes.visible, CENTER, inner_a, inner_b);

		let point = [inner_a[0] as f32, inner_a[1] as f32];
		if meshes.line_loop.last() != Some(&point) {
			meshes.line_loop.push(point);
		}
	}

	if meshes.line_loop.len() > 1 && meshes.line_loop.first() == meshes.line_loop.last() {
		meshes.line_loop.pop();
	}

	if meshes.visible.is_empty() || meshes.line_loop.len() < 3 {
		return EyeVisibilityMeshes::default();
	}

	meshes
}

#[cfg(test)]
mod tests {
	use super::*;

	fn mesh_area(vertices: &[[f32; 2]]) -> f64 {
		vertices
			.as_chunks::<3>()
			.0
			.iter()
			.map(|t| {
				let a = [t[0][0] as f64, t[0][1] as f64];
				let b = [t[1][0] as f64, t[1][1] as f64];
				let c = [t[2][0] as f64, t[2][1] as f64];
				cross(sub(b, a), sub(c, a)) * 0.5
			})
			.sum()
	}

	#[test]
	fn full_square_boundary_has_no_hidden_area() {
		let boundary = [[0.0, 0.0], [1.0, 0.0], [1.0, 1.0], [0.0, 1.0]];
		let meshes = triangulate_visibility(&boundary);
		assert!(meshes.hidden.is_empty());
		assert!((mesh_area(&meshes.visible) - 1.0).abs() < 1e-6);
	}

	#[test]
	fn offset_square_complement_areas() {
		let boundary = [[0.2, 0.3], [0.8, 0.3], [0.8, 0.7], [0.2, 0.7]];
		let meshes = triangulate_visibility(&boundary);

		assert!(meshes.line_loop.len() >= 4);
		assert!((mesh_area(&meshes.visible) - 0.24).abs() < 1e-6);
		assert!((mesh_area(&meshes.hidden) - 0.76).abs() < 1e-6);
		assert_ne!(meshes.line_loop.first(), meshes.line_loop.last());
	}

	#[test]
	fn rejects_invalid_boundaries() {
		assert!(triangulate_visibility(&[]).hidden.is_empty());
		assert_eq!(
			triangulate_visibility(&[[0.2, 0.2], [f32::NAN, 0.5], [0.8, 0.8]]),
			EyeVisibilityMeshes::default()
		);
		assert_eq!(
			triangulate_visibility(&[[0.2, 0.2], [1.2, 0.5], [0.8, 0.8]]),
			EyeVisibilityMeshes::default()
		);
	}

	#[test]
	fn compute_distortion_uv_mapping_respects_inverse() {
		assert_eq!(distort_input_uv(0.2, 0.1, true), [0.2, 0.9]);
		assert_eq!(distort_input_uv(0.2, 0.1, false), [0.2, 0.1]);
	}

	#[test]
	fn boundary_tracks_valid_uv_domain() {
		let boundary = trace_visibility_boundary(|u, v| {
			(0.05..=0.90).contains(&u) && (0.10..=0.80).contains(&v)
		});
		assert_eq!(boundary.len(), BOUNDARY_SAMPLES);

		let min_x = boundary.iter().map(|p| p[0]).fold(f32::INFINITY, f32::min);
		let max_x = boundary
			.iter()
			.map(|p| p[0])
			.fold(f32::NEG_INFINITY, f32::max);
		let min_y = boundary.iter().map(|p| p[1]).fold(f32::INFINITY, f32::min);
		let max_y = boundary
			.iter()
			.map(|p| p[1])
			.fold(f32::NEG_INFINITY, f32::max);

		assert!((min_x - 0.05).abs() < 0.005, "min_x={min_x}");
		assert!((max_x - 0.90).abs() < 0.005, "max_x={max_x}");
		assert!((min_y - 0.10).abs() < 0.005, "min_y={min_y}");
		assert!((max_y - 0.80).abs() < 0.005, "max_y={max_y}");

		let meshes = triangulate_visibility(&boundary);
		assert!((mesh_area(&meshes.visible) - 0.85 * 0.70).abs() < 0.01);
		assert!((mesh_area(&meshes.hidden) - (1.0 - 0.85 * 0.70)).abs() < 0.01);
	}
}
