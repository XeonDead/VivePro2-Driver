
type Point = [f64; 2];
#[derive(Debug, Clone, Default)]
pub struct EyeVisibilityMeshes {
    pub hidden: Vec<[f32; 2]>,
    pub visible: Vec<[f32; 2]>,
    pub line_loop: Vec<[f32; 2]>,
}

const CENTER: Point = [0.5, 0.5];
const EPSILON: f64 = 1e-10;

fn sub(a: Point, b: Point) -> Point {
    [a[0] - b[0], a[1] - b[1]]
}

fn cross(a: Point, b: Point) -> f64 {
    a[0] * b[1] - a[1] * b[0]
}

fn angle(p: Point) -> f64 {
    let d = sub(p, CENTER);
    d[1].atan2(d[0]).rem_euclid(std::f64::consts::TAU)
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

        if t >= 0.0
            && u >= -EPSILON
            && u <= 1.0 + EPSILON
            {
                nearest = nearest.min(t);
            }
    }

    nearest.is_finite().then_some(nearest)
}

fn push_triangle(
    output: &mut Vec<[f32; 2]>,
    a: Point,
    b: Point,
    c: Point,
) {
    let area = cross(sub(b, a), sub(c, a));

    if area.abs() < EPSILON {
        return;
    }

    // Consistent positive winding in UV coordinates.
    let vertices = if area > 0.0 {
        [a, b, c]
    } else {
        [a, c, b]
    };

    output.extend(
        vertices.iter().map(|p| [p[0] as f32, p[1] as f32])
    );
}

pub fn triangulate_visibility(
    boundary: &[[f32; 2]],
) -> EyeVisibilityMeshes {
    if boundary.len() < 3 {
        return EyeVisibilityMeshes::default();
    }

    if boundary.iter().flatten().any(|v| {
        !v.is_finite() || !(0.0..=1.0).contains(v)
    }) {
        return EyeVisibilityMeshes::default();
    }

    let boundary: Vec<Point> = boundary
    .iter()
    .map(|p| [p[0] as f64, p[1] as f64])
    .collect();

    let corners = [
        [0.0, 0.0],
        [1.0, 0.0],
        [1.0, 1.0],
        [0.0, 1.0],
    ];

    let mut angles: Vec<f64> = boundary
    .iter()
    .chain(corners.iter())
    .map(|&p| angle(p))
    .collect();

    angles.sort_by(f64::total_cmp);

    angles.dedup_by(|a, b| {
        (*a - *b).abs() < EPSILON
    });

    let mut rings = Vec::with_capacity(angles.len());

    for theta in angles {
        let direction = [theta.cos(), theta.sin()];

        let outer_distance =
        0.5 / direction[0].abs().max(direction[1].abs());

        let Some(inner_distance) =
        intersect_boundary(direction, &boundary)
        else {
            return EyeVisibilityMeshes::default();
        };

        if inner_distance <= EPSILON {
            return EyeVisibilityMeshes::default();
        }

        let inner = point_on_ray(
            direction,
            inner_distance.min(outer_distance),
        );

        let outer = point_on_ray(
            direction,
            outer_distance,
        );

        rings.push((inner, outer));
    }

    let mut meshes = EyeVisibilityMeshes {
        hidden: Vec::with_capacity(rings.len() * 6),
        visible: Vec::with_capacity(rings.len() * 3),
        line_loop: Vec::with_capacity(rings.len()),
    };

    for i in 0..rings.len() {
        let (inner_a, outer_a) = rings[i];

        let (inner_b, outer_b) =
        rings[(i + 1) % rings.len()];

        // Standard Hidden Area Mesh.
        push_triangle(
            &mut meshes.hidden,
            inner_a,
            outer_a,
            outer_b,
        );

        push_triangle(
            &mut meshes.hidden,
            inner_a,
            outer_b,
            inner_b,
        );

        // Inverse / Visible Area Mesh.
        push_triangle(
            &mut meshes.visible,
            CENTER,
            inner_a,
            inner_b,
        );

        // Line Loop: ordered boundary vertices.
        let point = [
            inner_a[0] as f32,
            inner_a[1] as f32,
        ];

        if meshes.line_loop.last() != Some(&point) {
            meshes.line_loop.push(point);
        }
    }

    // The loop is implicitly closed.
    if meshes.line_loop.len() > 1
        && meshes.line_loop.first()
        == meshes.line_loop.last()
        {
            meshes.line_loop.pop();
        }

        if meshes.visible.is_empty()
            || meshes.line_loop.len() < 3
            {
                return EyeVisibilityMeshes::default();
            }

            meshes
}

// Preserve the original interface and existing tests.
#[cfg(test)]
pub fn triangulate_hidden_area(
    boundary: &[[f32; 2]],
) -> Vec<[f32; 2]> {
    triangulate_visibility(boundary).hidden
}



#[cfg(test)]
mod tests {
    use super::*;

    fn mesh_area(vertices: &[[f32; 2]]) -> f64 {
        vertices
        .chunks_exact(3)
        .map(|t| {
            let a = [t[0][0] as f64, t[0][1] as f64];
            let b = [t[1][0] as f64, t[1][1] as f64];
            let c = [t[2][0] as f64, t[2][1] as f64];

            cross(sub(b, a), sub(c, a)) * 0.5
        })
        .sum()
    }

    #[test]
    fn full_visible_square() {
        let boundary = [
            [0.0, 0.0],
            [1.0, 0.0],
            [1.0, 1.0],
            [0.0, 1.0],
        ];

        assert!(triangulate_hidden_area(&boundary).is_empty());
    }

    #[test]
    fn centered_visible_square() {
        let boundary = [
            [0.25, 0.25],
            [0.75, 0.25],
            [0.75, 0.75],
            [0.25, 0.75],
        ];

        let mesh = triangulate_hidden_area(&boundary);

        assert!(!mesh.is_empty());
        assert_eq!(mesh.len() % 3, 0);
        assert!((mesh_area(&mesh) - 0.75).abs() < 1e-6);
    }
    #[test]
    fn visibility_mesh_complements() {
        let boundary = [
            [0.25, 0.25],
            [0.75, 0.25],
            [0.75, 0.75],
            [0.25, 0.75],
        ];

        let meshes = triangulate_visibility(&boundary);

        let hidden = mesh_area(&meshes.hidden);
        let visible = mesh_area(&meshes.visible);

        assert!((hidden - 0.75).abs() < 1e-6);
        assert!((visible - 0.25).abs() < 1e-6);

        assert!((hidden + visible - 1.0).abs() < 1e-6);

        assert!(meshes.line_loop.len() >= 3);

        assert_ne!(
            meshes.line_loop.first(),
                   meshes.line_loop.last()
        );
    }
    #[test]
    fn vive_pro_2_geometry() {
        for (cx, cy, phase) in [
            (0.07434641_f32, -0.00245098_f32, 0.0_f32),
            (-0.07271242_f32, -0.00571895_f32,
             std::f32::consts::PI),
        ] {
            let radius = cx.abs() + 0.5;

            let boundary: Vec<[f32; 2]> = (0..80)
            .map(|n| {
                let a = n as f32 * 0.07853982 + phase;

                [
                    (a.cos() * radius + cx + 0.5)
                    .clamp(0.0, 1.0),
                 (a.sin() * radius + cy + 0.5)
                 .clamp(0.0, 1.0),
                ]
            })
            .collect();

            let mesh = triangulate_hidden_area(&boundary);

            let mut visible_area = 0.0_f64;

            for i in 0..boundary.len() {
                let a = boundary[i];
                let b = boundary[(i + 1) % boundary.len()];

                visible_area +=
                a[0] as f64 * b[1] as f64
                - a[1] as f64 * b[0] as f64;
            }

            visible_area = visible_area.abs() * 0.5;

            let hidden_area = mesh_area(&mesh);

            println!(
                "Vertices: {}, triangles: {}, hidden: {:.4}%",
                mesh.len(),
                     mesh.len() / 3,
                     hidden_area * 100.0,
            );

            assert!(!mesh.is_empty());
            assert_eq!(mesh.len() % 3, 0);
            assert!(
                (visible_area + hidden_area - 1.0).abs() < 1e-6
            );
        }
    }
}

