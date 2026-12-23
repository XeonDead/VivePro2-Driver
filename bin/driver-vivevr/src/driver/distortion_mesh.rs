use delaunator::{triangulate, Point};
use lens_distortion::{DistortOutput, Eye, LensClient};

/// HTC Smart Distortion Mesh vertex.
/// Nine floats, 36 bytes, matching ViveVRCompositor.
#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct DistortionVertex {
    pub position: [f32; 2],
    pub red: [f32; 2],
    pub green: [f32; 2],
    pub blue: [f32; 2],
    pub eye: f32,
}

const _: () = assert!(
    std::mem::size_of::<DistortionVertex>() == 0x24
);

#[derive(Debug)]
pub struct SmartDistortionMesh {
    pub vertices: Vec<DistortionVertex>,
    pub indices: Vec<u16>,
    pub eye_vertex_counts: [usize; 2],
    pub eye_triangle_counts: [usize; 2],
}

pub fn build_smart_distortion_mesh(
    lens: &dyn LensClient,
    points: &[Vec<[f32; 2]>; 2],
) -> Result<SmartDistortionMesh, String> {
    let mut mesh = SmartDistortionMesh {
        vertices: Vec::new(),
        indices: Vec::new(),
        eye_vertex_counts: [0; 2],
        eye_triangle_counts: [0; 2],
    };

    for (eye_index, eye_points) in points.iter().enumerate() {
        let eye = match eye_index {
            0 => Eye::Left,
            _ => Eye::Right,
        };

        if eye_points.len() < 3 {
            return Err(format!(
                "Insufficient Smart Mesh points for eye {}",
                eye_index
            ));
        }

        let base_vertex = mesh.vertices.len();

        let mut coordinates =
        Vec::<Point>::with_capacity(eye_points.len());

        for &[u, v] in eye_points {
            if !u.is_finite() || !v.is_finite()
                || !(0.0..=1.0).contains(&u)
                || !(0.0..=1.0).contains(&v)
                {
                    return Err("Invalid Smart Mesh point".into());
                }

                // Combined stereo clip-space position.
                let x = if eye_index == 0 {
                    u - 1.0
                } else {
                    u
                };

                let y = v * 2.0 - 1.0;

                // Reproduce HTC's per-eye triangulation space.
                let triangulation_x = if eye_index == 0 {
                    x * 2.0 + 1.0
                } else {
                    x * 2.0 - 1.0
                };

                coordinates.push(Point {
                    x: triangulation_x as f64,
                    y: y as f64,
                });

                // Original HTC lens distortion.
                let distortion = lens
                .distort(eye, [u, v])
                .map_err(|err| err.to_string())?;

                let transform_uv = |uv: [f32; 2]| {
                    [
                        uv[0] * 0.5 + eye_index as f32 * 0.5,
                        1.0 - uv[1],
                    ]
                };

                let vertex = DistortionVertex {
                    position: [x, y],
                    red: transform_uv(distortion.red),
                    green: transform_uv(distortion.green),
                    blue: transform_uv(distortion.blue),
                    eye: eye_index as f32,
                };

                if !vertex.red.iter()
                    .chain(vertex.green.iter())
                    .chain(vertex.blue.iter())
                    .all(|v| v.is_finite())
                    {
                        return Err("Invalid distortion UV".into());
                    }

                    mesh.vertices.push(vertex);
        }

        // Triangulate each eye independently.
        let result = triangulate(&coordinates);

        if result.triangles.is_empty() {
            return Err(format!(
                "Triangulation failed for eye {}",
                eye_index
            ));
        }

        mesh.eye_vertex_counts[eye_index] = eye_points.len();
        mesh.eye_triangle_counts[eye_index] =
        result.triangles.len() / 3;

        // HTC reverses the order of each triangle's indices.
        for triangle in result.triangles.chunks_exact(3) {
            for &index in triangle.iter().rev() {
                let combined_index =
                u16::try_from(base_vertex + index)
                .map_err(|_| {
                    "Smart Mesh index overflow".to_string()
                })?;

                mesh.indices.push(combined_index);
            }
        }
    }

    Ok(mesh)
}
/// Calculate barycentric coordinates of p inside triangle abc.
fn barycentric(
    p: [f32; 2],
    a: [f32; 2],
    b: [f32; 2],
    c: [f32; 2],
) -> Option<[f32; 3]> {
    let v0 = [b[0] - a[0], b[1] - a[1]];
    let v1 = [c[0] - a[0], c[1] - a[1]];
    let v2 = [p[0] - a[0], p[1] - a[1]];

    let denominator =
    v0[0] * v1[1] - v1[0] * v0[1];

    if denominator.abs() < 1.0e-12 {
        return None;
    }

    let wb =
    (v2[0] * v1[1] - v1[0] * v2[1])
    / denominator;

    let wc =
    (v0[0] * v2[1] - v2[0] * v0[1])
    / denominator;

    let wa = 1.0 - wb - wc;

    const EPSILON: f32 = 1.0e-6;

    if wa >= -EPSILON
        && wb >= -EPSILON
        && wc >= -EPSILON
        {
            Some([wa, wb, wc])
        } else {
            None
        }
}

impl SmartDistortionMesh {
    pub fn interpolate(
        &self,
        eye: Eye,
        uv: [f32; 2],
    ) -> Option<DistortOutput> {
        let eye_index = match eye {
            Eye::Left => 0,
            Eye::Right => 1,
        };

        // Convert per-eye UV to HTC stereo clip space.
        let p = [
            if eye_index == 0 {
                uv[0] - 1.0
            } else {
                uv[0]
            },
            uv[1] * 2.0 - 1.0,
        ];

        let first_index = if eye_index == 0 {
            0
        } else {
            self.eye_triangle_counts[0] * 3
        };

        let last_index =
        first_index + self.eye_triangle_counts[eye_index] * 3;

        let indices =
        self.indices.get(first_index..last_index)?;

        for triangle in indices.chunks_exact(3) {
            let a = &self.vertices[triangle[0] as usize];
            let b = &self.vertices[triangle[1] as usize];
            let c = &self.vertices[triangle[2] as usize];

            // Cheap bounding-box rejection.
            let min_x = a.position[0]
            .min(b.position[0])
            .min(c.position[0]);

            let max_x = a.position[0]
            .max(b.position[0])
            .max(c.position[0]);

            let min_y = a.position[1]
            .min(b.position[1])
            .min(c.position[1]);

            let max_y = a.position[1]
            .max(b.position[1])
            .max(c.position[1]);

            if p[0] < min_x || p[0] > max_x
                || p[1] < min_y || p[1] > max_y
                {
                    continue;
                }

                let Some(w) = barycentric(
                    p,
                    a.position,
                    b.position,
                    c.position,
                ) else {
                    continue;
                };

                let interpolate_uv = |
                a: [f32; 2],
                b: [f32; 2],
                c: [f32; 2],
                | {
                    [
                        w[0] * a[0] + w[1] * b[0] + w[2] * c[0],
                        w[0] * a[1] + w[1] * b[1] + w[2] * c[1],
                    ]
                };

                // Convert HTC stereo texture coordinates
                // back to per-eye LDC coordinates.
                let restore_uv = |uv: [f32; 2]| {
                    [
                        uv[0] * 2.0 - eye_index as f32,
                        1.0 - uv[1],
                    ]
                };

                return Some(DistortOutput {
                    red: restore_uv(interpolate_uv(
                        a.red, b.red, c.red,
                    )),
                    green: restore_uv(interpolate_uv(
                        a.green, b.green, c.green,
                    )),
                    blue: restore_uv(interpolate_uv(
                        a.blue, b.blue, c.blue,
                    )),
                });
        }

        // Outside the triangulated convex hull.
        None
    }
}


pub fn compare_smart_distortion_mesh(
    lens: &dyn LensClient,
    mesh: &SmartDistortionMesh,
) -> Result<(), String> {
    const GRID: usize = 64;

    for eye in [Eye::Left, Eye::Right] {
        let mut errors = Vec::<f64>::new();
        let mut sum_squared = 0.0f64;

        let mut matched = 0usize;
        let mut missing = 0usize;
        let mut outside = 0usize;
        let mut validity_mismatch = 0usize;

        let mut worst_uv = [0.0f32; 2];
        let mut max_error = 0.0f64;

        let valid = |uv: [f32; 2]| {
            uv.iter().all(|v| {
                v.is_finite() && (0.0..=1.0).contains(v)
            })
        };

        for y in 0..=GRID {
            for x in 0..=GRID {
                let uv = [
                    x as f32 / GRID as f32,
                    y as f32 / GRID as f32,
                ];

                let Some(interpolated) =
                mesh.interpolate(eye, uv)
                else {
                    missing += 1;
                    continue;
                };

                let direct = lens
                .distort(eye, uv)
                .map_err(|err| err.to_string())?;

                matched += 1;

                let direct_channels = [
                    direct.red,
                    direct.green,
                    direct.blue,
                ];

                let mesh_channels = [
                    interpolated.red,
                    interpolated.green,
                    interpolated.blue,
                ];

                for (a, b) in direct_channels
                    .into_iter()
                    .zip(mesh_channels)
                    {
                        let direct_valid = valid(a);
                        let mesh_valid = valid(b);

                        if direct_valid != mesh_valid {
                            validity_mismatch += 1;
                            continue;
                        }

                        if !direct_valid {
                            outside += 1;
                            continue;
                        }

                        let dx = a[0] as f64 - b[0] as f64;
                        let dy = a[1] as f64 - b[1] as f64;

                        let error = dx.hypot(dy);

                        sum_squared += error * error;
                        errors.push(error);

                        if error > max_error {
                            max_error = error;
                            worst_uv = uv;
                        }
                    }
            }
        }

        errors.sort_by(|a, b| a.total_cmp(b));

        let percentile = |p: f64| {
            if errors.is_empty() {
                return f64::NAN;
            }

            let index =
            ((errors.len() - 1) as f64 * p)
            .round() as usize;

            errors[index]
        };

        let rms = if errors.is_empty() {
            f64::NAN
        } else {
            (sum_squared / errors.len() as f64).sqrt()
        };

        tracing::info!(
                "HTC Mesh Compare: eye={:?}, \
                matched={}, missing={}, \
                valid_channels={}, outside_channels={}, \
                validity_mismatch={}",
                eye,
                matched,
                missing,
                errors.len(),
                outside,
                validity_mismatch,
                );

        tracing::info!(
                "HTC Mesh Compare: eye={:?}, \
                rms_uv={:.9}, median_uv={:.9}, \
                p95_uv={:.9}, p99_uv={:.9}, \
                max_uv={:.9}, worst_at={:?}",
                eye,
                rms,
                percentile(0.50),
                percentile(0.95),
                percentile(0.99),
                max_error,
                worst_uv,
                        );

            // Reference error expressed at native panel resolution.
            const REFERENCE_SIZE: f64 = 2448.0;

            tracing::info!(
                "HTC Mesh Compare: eye={:?}, \
                rms_ref_px={:.4}, p95_ref_px={:.4}, \
                p99_ref_px={:.4}, max_ref_px={:.4}",
                eye,
                rms * REFERENCE_SIZE,
                percentile(0.95) * REFERENCE_SIZE,
                percentile(0.99) * REFERENCE_SIZE,
                max_error * REFERENCE_SIZE,
        );
    }

    Ok(())
}
