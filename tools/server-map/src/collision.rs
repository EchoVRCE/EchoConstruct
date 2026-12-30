//! F section 9.2: unpack, check and count first, build last.

use crate::{Code, MapObject, Problem, ServerMap, blob, limits};
use serde_json::Value;
use std::ops::RangeInclusive;

const CELL_CM: i32 = 200;
/// Cells per axis that an i16 in centimetres can reach, and the lowest of them.
const CELLS: u32 = 328;
const LOWEST_CELL: i32 = -164;

/// Checked triangles in the level's own space. The host builds its own grid from them.
#[derive(Debug)]
pub struct Collision {
    pub bodies: Vec<Body>,
    pub triangles: usize,
    /// Entries that grids of 2 m cells will have, those of the objects' bodies among them.
    pub grid_entries: usize,
}

#[derive(Debug)]
pub struct Body {
    /// Centimetres.
    pub vertices: Vec<[i16; 3]>,
    pub triangles: Vec<[u16; 3]>,
    /// The disc and loose objects fly through it.
    pub objects_pass: bool,
    /// A door's wall. Such a body needs a grid of its own, since it moves.
    pub object: Option<BodyObject>,
}

/// The object that switches and moves a body.
#[derive(Clone, Debug)]
pub struct BodyObject {
    pub target: String,
    pub object: MapObject,
    /// At the start.
    pub on: bool,
}

fn bad(at: &str, text: impl Into<String>) -> Problem {
    Problem::new(Code::BadCollision, format!("/collision{at}"), text)
}

/// For each body the object it belongs to, if any.
fn objects(block: &Value, bodies: usize, map: &ServerMap) -> Result<Vec<Option<BodyObject>>, Problem> {
    let mut object_of = vec![None; bodies];
    for (i, row) in block.get("objects").and_then(Value::as_array).into_iter().flatten().enumerate() {
        let name = row.get("target").and_then(Value::as_str).unwrap_or("");
        let object = map.object(name).map_err(|why| Problem::new(Code::BadRef, format!("/collision/objects/{i}/target"), why))?;
        let body = row.get("body").and_then(Value::as_f64).unwrap_or(0.0) as usize;
        let at = format!("/objects/{i}/body");
        let Some(owner) = object_of.get_mut(body) else {
            return Err(bad(&at, format!("no such body; the last one is {}", bodies - 1)));
        };
        if owner.is_some() {
            return Err(Problem::new(
                Code::Twice,
                format!("/collision{at}"),
                format!("body {body} belongs to an object already"),
            ));
        }
        let on = row.get("on").and_then(Value::as_bool).unwrap_or(true);
        *owner = Some(BodyObject { target: name.to_owned(), object, on });
    }
    Ok(object_of)
}

pub fn check(block: &Value, map: &ServerMap) -> Result<Collision, Problem> {
    let within = |name: &str, least: usize, most: usize| {
        let n = block.get(name).and_then(Value::as_f64).unwrap_or(0.0) as usize;
        if (least..=most).contains(&n) {
            Ok(n)
        } else {
            Err(bad(&format!("/{name}"), format!("{n} is outside of {least} to {most}")))
        }
    };
    let size = within("size", 36, limits::COLLISION_BYTES)?;
    let bodies = within("bodies", 1, limits::BODIES)?;
    let triangles = within("triangles", 1, limits::TRIANGLES)?;

    let raw = blob::unpack(block, "/collision", size, Code::BadCollision)?;
    let object_of = objects(block, bodies, map)?;
    let grid_entries = walk(&raw, &object_of, triangles)?;

    let mut pass = vec![false; bodies];
    for (i, v) in block.get("objects_pass").and_then(Value::as_array).into_iter().flatten().enumerate() {
        match pass.get_mut(v.as_f64().unwrap_or(0.0) as usize) {
            Some(p) => *p = true,
            None => {
                let at = format!("/collision/objects_pass/{i}");
                return Err(Problem::new(Code::BadRef, at, format!("no such body; the last one is {}", bodies - 1)));
            }
        }
    }
    Ok(build(&raw, &pass, object_of, triangles, grid_entries))
}

/// Reads the block front to back. `None` when it ends too early.
struct Cursor<'a>(&'a [u8]);

impl<'a> Cursor<'a> {
    fn u32(&mut self) -> Option<usize> {
        let (head, rest) = self.0.split_first_chunk::<4>()?;
        self.0 = rest;
        Some(u32::from_le_bytes(*head) as usize)
    }

    /// `n` rows of three 16-bit numbers.
    fn rows(&mut self, n: usize) -> Option<&'a [[u8; 6]]> {
        let (head, rest) = self.0.split_at_checked(n.checked_mul(6)?)?;
        self.0 = rest;
        Some(head.as_chunks::<6>().0)
    }
}

fn vertex(row: &[u8; 6]) -> [i16; 3] {
    std::array::from_fn(|k| i16::from_le_bytes([row[2 * k], row[2 * k + 1]]))
}

fn corners(row: &[u8; 6]) -> [u16; 3] {
    std::array::from_fn(|k| u16::from_le_bytes([row[2 * k], row[2 * k + 1]]))
}

/// Steps 3 and 4 of F 9.2. Returns the number of grid entries.
fn walk(raw: &[u8], object_of: &[Option<BodyObject>], stated: usize) -> Result<usize, Problem> {
    let mut cursor = Cursor(raw);
    if cursor.u32() != Some(object_of.len()) {
        return Err(bad("/bodies", "the block holds another number of bodies"));
    }
    let (mut total, mut of_objects) = (0, 0);
    let mut entries: Vec<u32> = Vec::new();
    for (b, object) in object_of.iter().enumerate() {
        let too_short = || bad("", format!("body {b}: the block is too short for its counts"));
        let vertex_count = cursor.u32().ok_or_else(too_short)?;
        let triangle_count = cursor.u32().ok_or_else(too_short)?;
        if vertex_count > 65_535 {
            return Err(bad("", format!("body {b}: {vertex_count} vertices, at most 65535 are allowed")));
        }
        if triangle_count > stated - total {
            return Err(bad("/triangles", format!("body {b} brings more triangles than the stated {stated}")));
        }
        if object.is_some() && triangle_count > limits::OBJECT_TRIANGLES {
            let most = limits::OBJECT_TRIANGLES;
            return Err(bad(
                "",
                format!("body {b} belongs to an object and has {triangle_count} triangles, at most {most} are allowed"),
            ));
        }
        if object.is_some() {
            of_objects += triangle_count;
            if of_objects > limits::STANDING_TRIANGLES {
                let most = limits::STANDING_TRIANGLES;
                return Err(bad("", format!("the bodies of objects have more than {most} triangles in all")));
            }
        }
        total += triangle_count;
        let vertices = cursor.rows(vertex_count).ok_or_else(too_short)?;
        let triangles = cursor.rows(triangle_count).ok_or_else(too_short)?;
        for (t, row) in triangles.iter().enumerate() {
            let mut points = [[0i16; 3]; 3];
            for (point, corner) in points.iter_mut().zip(corners(row)) {
                let Some(row) = vertices.get(usize::from(corner)) else {
                    let text = format!("body {b}, triangle {t}: vertex {corner} of {vertex_count}, counted from 0");
                    return Err(bad("", text));
                };
                *point = vertex(row);
            }
            // Older files have doors of any size: only the total bounds those.
            let widest = if object.is_none() { limits::CELLS_PER_TRIANGLE } else { limits::GRID_ENTRIES };
            count_cells(&points, widest, &mut entries).map_err(|text| bad("", format!("body {b}, triangle {t}: {text}")))?;
        }
    }
    if total != stated {
        return Err(bad("/triangles", format!("the block holds {total} triangles, not {stated}")));
    }
    if !cursor.0.is_empty() {
        return Err(bad("", format!("{} bytes are left over", cursor.0.len())));
    }
    entries.sort_unstable();
    let busiest = entries.chunk_by(|a, b| a == b).map(<[u32]>::len).max().unwrap_or(0);
    if busiest > limits::TRIANGLES_PER_CELL {
        let most = limits::TRIANGLES_PER_CELL;
        return Err(bad("", format!("{busiest} triangles in one grid cell, at most {most} are allowed")));
    }
    Ok(entries.len())
}

fn count_cells(points: &[[i16; 3]; 3], widest: usize, entries: &mut Vec<u32>) -> Result<(), String> {
    let [x, y, z]: [RangeInclusive<u32>; 3] = std::array::from_fn(|k| {
        let [a, b, c] = points.map(|p| p[k]);
        let cell = |cm: i16| (i32::from(cm).div_euclid(CELL_CM) - LOWEST_CELL) as u32;
        cell(a.min(b).min(c))..=cell(a.max(b).max(c))
    });
    let along = |r: &RangeInclusive<u32>| (r.end() - r.start() + 1) as usize;
    let cells = along(&x) * along(&y) * along(&z);
    if cells > widest {
        return Err(format!("covers {cells} grid cells, at most {widest} are allowed; split it"));
    }
    if entries.len() + cells > limits::GRID_ENTRIES {
        return Err(format!("more than {} grid entries in all", limits::GRID_ENTRIES));
    }
    for x in x {
        for y in y.clone() {
            entries.extend(z.clone().map(|z| (x * CELLS + y) * CELLS + z));
        }
    }
    Ok(())
}

/// Only for a block that `walk` has passed.
fn build(raw: &[u8], pass: &[bool], object_of: Vec<Option<BodyObject>>, triangles: usize, grid_entries: usize) -> Collision {
    let mut cursor = Cursor(raw);
    cursor.u32();
    let bodies = pass.iter().zip(object_of).map(|(&objects_pass, object)| {
        let (vertices, triangles) = (cursor.u32().unwrap_or(0), cursor.u32().unwrap_or(0));
        Body {
            vertices: cursor.rows(vertices).unwrap_or_default().iter().map(vertex).collect(),
            triangles: cursor.rows(triangles).unwrap_or_default().iter().map(corners).collect(),
            objects_pass,
            object,
        }
    });
    Collision { bodies: bodies.collect(), triangles, grid_entries }
}
