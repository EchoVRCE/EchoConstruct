//! Every file in `cases/`: `good/` must load, `bad/<code>/` must be refused with that code first.

use echo_script::{Act, HostStep, Limits};
use echo_server_map::*;
use std::collections::BTreeSet;
use std::fs;
use std::path::{Path, PathBuf};

const STOCK: [&str; 2] = ["mpl_arena_a", "mpl_lobby_b2"];
const STEP_A: [Capability; 2] = [Capability::Ids, Capability::Vars];

fn cases(folder: &str) -> Vec<PathBuf> {
    let folder = Path::new(env!("CARGO_MANIFEST_DIR")).join("cases").join(folder);
    let entries = fs::read_dir(&folder).unwrap_or_else(|e| panic!("{}: {e}", folder.display()));
    let mut paths: Vec<_> = entries.map(|e| e.unwrap().path()).collect();
    paths.sort();
    paths
}

fn good(name: &str) -> Vec<u8> {
    fs::read(Path::new(env!("CARGO_MANIFEST_DIR")).join(format!("cases/good/{name}.server.json"))).unwrap()
}

struct Server;

impl echo_script::Host for Server {
    fn steps() -> &'static [HostStep<Server>] {
        const {
            &[
                HostStep::act("ServerNews", &["text"], |_, _| Act::Done),
                HostStep::act("R15NetSetInt", &["name", "value"], |_, _| Act::Done),
            ]
        }
    }
}

fn load_all(bytes: &[u8], host: &Host) -> Result<(Loaded, programs::Programs<Server>), Vec<Problem>> {
    let mut loaded = load(bytes, host)?;
    let programs = programs::load(&mut loaded, &Limits::default())?;
    Ok((loaded, programs))
}

/// As a host that has switched on exactly this file for the stock arena.
fn load_with(bytes: &[u8], have: &[Capability]) -> Result<Loaded, Vec<Problem>> {
    use sha2::{Digest, Sha256};
    let sum = Sha256::digest(bytes).into();
    load(bytes, &Host { have, stock: &STOCK, allowed: &[("mpl_arena_a", sum)] })
}

#[test]
fn good_files_load() {
    for path in cases("good") {
        let name = path.file_name().unwrap().to_string_lossy().replace(".server.json", "");
        let mut loaded = load_with(&fs::read(&path).unwrap(), &Capability::ALL).unwrap_or_else(|p| panic!("{name}: {}", p[0]));
        programs::load::<Server>(&mut loaded, &Limits::default()).unwrap_or_else(|p| panic!("{name}: {}", p[0]));
        let warnings = match name.as_str() {
            "missing_scripts" => 2,
            "unknown_field" | "unknown_use" | "newer_places" | "newer_scripts" | "newer_flow" => 1,
            // the script `lights` needs a step the server lacks
            "scripts_optional"
            | "scripts_unlisted"
            | "everything"
            | "rules_script_alone"
            | "objects_by_hash"
            | "step_missing_so_instead" => 1,
            _ => 0,
        };
        // few of these small maps have a script that ends a match
        let told = loaded.warnings.iter().filter(|w| !w.text.contains("ends a match")).count();
        assert_eq!(told, warnings, "{name}: {:?}", loaded.warnings);
        if name == "door" {
            let collision = loaded.map.collision().unwrap();
            let wall = collision.bodies[1].object.as_ref().unwrap();
            assert_eq!(
                (wall.target.as_str(), wall.object.handle, wall.on),
                ("rules", Some(loaded.map.target("rules")[0]), false)
            );
            assert!(collision.bodies[0].object.is_none());
            assert_eq!(collision.grid_entries, 1 + 33 * 17 * 33, "a door's wall counts like any other");
        }
        if name == "everything" {
            assert_eq!(loaded.map.streams[1][0].part, Some(Piece::Clock));
            assert_eq!(loaded.map.balance[0].json["round_rules"]["round_time"], 420.0);
        }
        assert!(loaded.map.modes.iter().all(|m| m.runs().is_some()), "{name}");
    }
}

#[test]
fn bad_files_give_their_code() {
    let mut codes = BTreeSet::new();
    for folder in cases("bad") {
        let code = folder.file_name().unwrap().to_string_lossy().into_owned();
        for path in cases(&format!("bad/{code}")) {
            let allowed: &[_] =
                if path.ends_with("other_file_than_allowed.server.json") { &[("mpl_arena_a", [0; 32])] } else { &[] };
            let host = Host { have: &Capability::ALL, stock: &STOCK, allowed };
            let problems = load_all(&fs::read(&path).unwrap(), &host).err().unwrap_or_else(|| panic!("{} loads", path.display()));
            assert_eq!(problems[0].code.name(), code, "{}: {}", path.display(), problems[0]);
            assert!(problems.len() <= 20);
        }
        codes.insert(code);
    }
    assert_eq!(codes, Code::ALL.iter().map(|c| c.name().to_owned()).collect(), "a code has no case");
}

#[test]
fn sizes_are_checked_before_reading() {
    let host = Host { have: &Capability::ALL, stock: &STOCK, allowed: &[] };
    let code = |bytes: &[u8]| load(bytes, &host).unwrap_err()[0].code;
    assert_eq!(code(&vec![b' '; limits::FILE_BYTES + 1]), Code::TooBig);
    let mut padded = good("yard");
    padded.resize(limits::JSON_BYTES + 1000, b' ');
    assert_eq!(code(&padded), Code::TooBig);
    assert_eq!(code(&[b'['; 100_000]), Code::NotJson);
    assert_eq!(code(b""), Code::NotJson);
}

#[test]
fn a_server_with_step_a_only_takes_the_arena() {
    let loaded = load_with(&good("stock_arena"), &STEP_A).unwrap();
    assert_eq!(loaded.warnings.len(), 1, "{:?}", loaded.warnings);
    assert_eq!(loaded.map.modes[0].runs(), Some(Flow::Arena));
}

#[test]
fn ids_go_out_as_the_client_asks() {
    assert_eq!(name_hash("mpl_arena_a"), 0x576e_d3f8_428e_bc4b);
    let map = load_with(&good("stock_arena"), &Capability::ALL).unwrap().map;
    let row = map.client(map.level).unwrap();
    let wire = map.ids_reply(row, map.level).unwrap();
    assert_eq!(wire.len(), 8 + 21 * (8 + 2));
    assert_eq!(wire[..16], [map.level.to_le_bytes(), 0x53dd_c0e2_8407_fa17u64.to_le_bytes()].concat());
    assert_eq!(wire[8 + 21 * 8..][..2], [0x1b, 0xa0]);
    assert_eq!(map.disc_id(row), Some((0x428e_bc4b, 0)));
    assert_eq!(map.target("disc_fx"), [0xa01b]);
    assert_eq!(map.target("global"), [0x0fff]);
    assert!(map.target("nobody").is_empty());

    let map = load_with(&good("quest_row"), &Capability::ALL).unwrap().map;
    let quest = name_hash("example_koth_yard_lowspec");
    let row = map.client(quest).unwrap();
    assert_eq!(row.platform(), Platform::Quest);
    assert_eq!(map.ids_reply(row, quest).unwrap()[..8], quest.to_le_bytes());
    assert_eq!(map.ids_reply(row, 0xee), None, "the server's own list, under the Quest hash");
    assert_eq!(map.client(0xee).unwrap().platform(), Platform::Quest);
    assert!(map.client(0x3f99_15d3_001d_c28e).is_none(), "the players' level decides nothing");

    let map = load_with(&good("quest_names"), &Capability::ALL).unwrap().map;
    let ids = |row: ClientRow<'_>, level: u64| {
        let wire = map.ids_reply(row, level).unwrap();
        let (names, handles) = wire[8..].split_at((wire.len() - 8) / 10 * 8);
        (u64::from_le_bytes(names[..8].try_into().unwrap()), handles.to_vec())
    };
    let row = map.client(quest).unwrap();
    assert_eq!(ids(row, quest), (0xd1, vec![0x1d, 0, 0x1b, 0, 0x1f, 0]), "Quest's names and order, the PC numbers");
    assert_eq!(ids(row, 0xee), (0x4a13_7984_af8e_a0d1, vec![0, 0]));
    assert_eq!(ids(map.client(map.level).unwrap(), map.level).0, 0xa726_c499_3cb3_c6ef);
}

#[test]
fn objects_have_starting_places() {
    let map = load_with(&good("starting_places"), &Capability::ALL).unwrap().map;
    let Entries::Listed(entries) = &map.levels[0].entries else { panic!() };
    let door = Start { position: Some([4.0, 1.5, -2.0]), rotation: [0.0, 1.0, 0.0, 0.0], scale: [1.0, 2.0, 1.0], parent: Some(0xf1) };
    assert_eq!(entries[2].start, door);
    assert_eq!(entries[0].start, Start { position: None, rotation: [0.0, 0.0, 0.0, 1.0], scale: [1.0; 3], parent: None });
    assert_eq!(map.others.iter().map(|o| (o.name, o.start.parent)).collect::<Vec<_>>(), [(0xf1, Some(0xf2)), (0xf2, None)]);
    assert_eq!(map.disc_name, Some(0xf2));
}

/// Guards the server's frame against a small file whose motions carry thousands of objects each.
#[test]
fn motions_carry_only_so_much() {
    // 64 motions of one object that everything hangs on; `nested`: 64 more of the first of these, which carries the rest.
    let load = |hanging: usize, nested: bool| {
        let mut file: serde_json::Value = serde_json::from_slice(&good("motions")).unwrap();
        let motion = file["motions"][1].clone();
        let top = "a726c4993cb3c6ef";
        let others = (0..hanging).map(|i| {
            let parent = if nested && i > 0 { format!("{:016x}", 0xf000) } else { top.to_owned() };
            serde_json::json!({"name": format!("{:016x}", 0xf000 + i), "level": "main", "parent": parent})
        });
        file["ids"]["others"] = others.collect();
        let movers = [top.to_owned(), format!("{:016x}", 0xf000)];
        let motions = movers.iter().take(if nested { 2 } else { 1 }).flat_map(|mover| (0..64).map(move |part| (mover, part)));
        let motions = motions.map(|(mover, part)| {
            let mut motion = motion.clone();
            motion["target"] = format!("actor/{mover}").into();
            motion["part"] = format!("{part:016x}").into();
            motion
        });
        file["motions"] = motions.collect();
        load_with(&serde_json::to_vec(&file).unwrap(), &Capability::ALL).map_err(|p| (p[0].code, p[0].to_string()))
    };
    assert!(load(2047, false).is_ok());
    let (code, text) = load(2048, false).err().unwrap();
    assert!(code == Code::TooBig && text.contains("131136 objects"), "{text}");
    // Each of the n moves with both, the top one with its own only: 64 + 128 n.
    assert!(load(1023, true).is_ok());
    assert!(load(1024, true).is_err());
}

/// Guards the lock of the disc: a condition on something that isn't there would never hold, and nobody would know why.
#[test]
fn a_match_names_only_what_the_map_has() {
    let load = |row: serde_json::Value| {
        let mut file: serde_json::Value = serde_json::from_slice(&good("stock_arena")).unwrap();
        file["match"] = serde_json::json!([row]);
        load_with(&serde_json::to_vec(&file).unwrap(), &Capability::ALL).map_err(|p| p[0].to_string())
    };
    let lock = |object: &str, test: serde_json::Value| load(serde_json::json!({"locks": [{"object": object, "when": [test]}]}));
    const SCORE: &str = "1c97052a21e09f11";
    let map = lock("disc", serde_json::json!({"key": SCORE, "is": [-1, 3]})).unwrap().map;
    let test = &map.matches[0].locks[0].when[0];
    assert!(test.mask == 0xffff_ffff && matches!(&test.against, Against::Is(v) if v[..] == [0xffff_ffff, 3]));
    let wrong = [
        lock("disc", serde_json::json!({"key": "0000000000000001", "is": [1]})),
        lock("disc", serde_json::json!({"key": SCORE, "is": ["00000001000000ff"]})),
        lock("disc", serde_json::json!({"key": SCORE, "is": [1], "is_not": [2]})),
        lock("ball", serde_json::json!({"key": SCORE, "is": [1]})),
    ];
    let wrong = wrong.map(|r| r.err().unwrap_or_default());
    for (problem, word) in wrong.iter().zip(["bad_ref", "bad_value", "exactly one", "no disc or loose object"]) {
        assert!(problem.contains(word), "{problem}");
    }
}

#[test]
fn variables_of_an_object_have_a_key_for_each_kind_of_client() {
    let var = 0x1659_3139_2dc3_2f8b;
    assert_eq!(object_var_key(0x43e2_da79_1464_2604, 0x00b8, FIRST_SCRIPT, var), 0x7503_df8c_72b9_af22);
    let disc = object_var_key(0x6daa_00a6_d33d_44b7, 0x002f, name_hash("mp_arena_disc"), 0x5ee3_2903_db5a_78ba);
    assert_eq!(disc, 0xa22d_90ef_70f6_fa83, "recorded in the lobby: of the disc's second script");
    let map = load_with(&good("variable_of_an_object"), &Capability::ALL).unwrap().map;
    let row = map.streams[0].last().unwrap();
    let keys = map.clients.iter().map(|c| map.var_key(map.client(c.level).unwrap(), row)).collect::<Vec<_>>();
    let handle = map.target("rules")[0];
    assert_eq!(keys, [row.key, object_var_key(name_hash("example_koth_yard_lowspec"), handle, FIRST_SCRIPT, var)]);
}

#[test]
fn places_and_collision_come_out_ready() {
    let map = load_with(&good("everything"), &Capability::ALL).unwrap().map;
    let goal = &map.places.goals[0];
    let length: f64 = goal.area.rotation.iter().map(|c| c * c).sum();
    assert!((length - 1.0).abs() < 1e-12);
    assert!(goal.area.contains(goal.area.centre) && !goal.area.contains([0.0, 1.5, -30.0]));
    // turned 73.7 degrees about y, the long side points along (0.28, 0, -0.96)
    assert!(goal.area.contains([0.28, 1.5, -36.96]) && !goal.area.contains([0.28, 1.5, -35.04]));
    assert_eq!(map.places.goals[1].zone_centre, [0.0, 1.5, -36.0]);
    assert_eq!((map.places.zones[0].says_enter, map.places.zones[0].says_leave), (Some(0xe1), None));
    assert!(map.places.zones[0].positions[0].contains([4.0, 0.0, 0.0]));
    let collision = map.collision().unwrap();
    assert_eq!((collision.bodies[0].triangles.len(), collision.bodies[0].vertices.len()), (12, 8));
    assert_eq!(map.streams[1][2].raw, 0xffff_ffff, "int -1 fills the low half only");
}

#[test]
fn a_goal_names_its_object() {
    let text = String::from_utf8(good("everything")).unwrap();
    let with = |target: &str| {
        let text = text.replacen(r#""defended_by":"#, &format!(r#""target":"{target}","defended_by":"#), 1);
        load_with(text.as_bytes(), &Capability::ALL)
    };
    let map = with("actor/00000000000000f5").unwrap().map;
    assert_eq!(map.places.goals[0].object, Some(MapObject { actor: 0xf5, level: 0, handle: None }));
    assert_eq!(map.places.goals[1].object, None, "older files have no target");
    let problem = &with("nobody").unwrap_err()[0];
    assert_eq!((problem.code, problem.at.as_str()), (Code::BadRef, "/places/goals/0/target"));
}

#[test]
fn lists_and_bit_fields_come_from_the_level() {
    let text = String::from_utf8(good("objects_by_hash")).unwrap();
    let with = |ty: &str, start: &str| {
        let row = |more: &str| format!(r#""object":"00000000000000f5","component":"0000000000000001",{more}"#);
        let list = row(&format!(r#""type":"{:016x}","most":2,"start":[{start}]"#, name_hash(ty)));
        let bits = row(r#""names":["0000000000000002"]"#);
        let text = text.replacen(r#""scripts":{"#, &format!(r#""scripts":{{"lists":[{{{list}}}],"bits":[{{{bits}}}],"#), 1);
        load_with(text.as_bytes(), &Capability::ALL).map(|l| l.map.scripts)
    };
    let scripts = with("INT", r#"{"i":4}"#).unwrap();
    assert_eq!((scripts.lists[0].most, scripts.lists[0].start.as_slice()), (2, [SetValue::Int(4)].as_slice()));
    assert_eq!(scripts.bits[0].names, [2]);
    assert_eq!(with("REAL", r#"{"i":4}"#).unwrap_err()[0].at, "/scripts/lists/0/start");
    assert_eq!(with("lamp", "").unwrap_err()[0].at, "/scripts/lists/0/type");
}

#[test]
fn a_loose_object_names_its_object() {
    let text = String::from_utf8(good("everything")).unwrap();
    assert_eq!(load_with(text.as_bytes(), &Capability::ALL).unwrap().map.loose[0].actor, None, "older files have no target");
    let with = |target: &str| {
        let text = text.replacen(r#""entry":1,"#, &format!(r#""entry":1,"target":"{target}","#), 1);
        load_with(text.as_bytes(), &Capability::ALL)
    };
    assert_eq!(with("actor/00000000000000f5").unwrap().map.loose[0].actor, Some(MapObject { actor: 0xf5, level: 0, handle: None }));
    let problem = &with("nobody").unwrap_err()[0];
    assert_eq!((problem.code, problem.at.as_str()), (Code::BadRef, "/objects/loose/0/target"));
    let touched = text.replacen(r#""entry":1,"#, r#""entry":1,"touch_entry":11,"#, 1);
    let loaded = load_with(touched.as_bytes(), &Capability::ALL).unwrap();
    assert_eq!((loaded.map.loose[0].object.touch_entry, loaded.warnings.len()), (Some(11), 0));
}

/// Guards a server's frame: discs times the zones that notice them. The export refuses such a map before.
#[test]
fn too_many_discs_for_the_zones_that_notice_them_are_refused() {
    let mut map: serde_json::Value = serde_json::from_slice(&good("everything")).unwrap();
    let (disc, mut zone) = (map["objects"]["loose"][0].clone(), map["places"]["zones"][0].clone());
    zone["positions"].as_array_mut().unwrap().truncate(1);
    let mut with = |discs: usize, zones: usize, notices: serde_json::Value| {
        let numbered = |row: &serde_json::Value, name: &str, i: usize| {
            let mut row = row.clone();
            if i > 0 {
                row["id"] = format!("{name}_{i}").into();
            }
            row
        };
        map["objects"]["loose"] = (0..discs)
            .map(|i| {
                let mut row = numbered(&disc, "more", i);
                (row["entry"], row["disc"]) = ((i + 1).into(), true.into());
                row
            })
            .collect();
        map["places"]["zones"] = (0..zones)
            .map(|i| {
                let mut row = numbered(&zone, "notices", i);
                row["notices"] = notices.clone();
                row
            })
            .collect();
        load_with(&serde_json::to_vec(&map).unwrap(), &Capability::ALL)
    };
    let both = serde_json::json!(["players", "discs"]);
    assert_eq!(with(49, 1000, both.clone()).err(), None, "50 discs with the map's own, and 1,000 zones");
    let problem = &with(50, 1000, both).unwrap_err()[0];
    assert_eq!((problem.code, problem.at.as_str()), (Code::TooBig, "/places/zones"));
    assert!(with(50, 1000, serde_json::json!(["players"])).is_ok(), "zones for players only don't count");
}

#[test]
fn scripts_come_out_with_their_objects_and_start_values() {
    let host = Host { have: &Capability::ALL, stock: &[], allowed: &[] };
    let (loaded, programs) = load_all(&good("objects_by_hash"), &host).unwrap();
    let map = &loaded.map;
    let by_hash = |level| MapObject { actor: 0xf5, level, handle: None };
    assert_eq!(map.scripts.run[0].object, by_hash(1));
    assert_eq!(map.places.zones[0].object, Some(by_hash(0)));
    assert_eq!(map.collision().unwrap().bodies[0].object.as_ref().unwrap().object, by_hash(0));
    assert!(map.scripts.run[0].set.contains(&("points".into(), SetValue::Int(5))));
    assert_eq!(map.scripts.programs[1].from, Some(FromGame { script: 0xf1, changed: false }));
    assert_eq!((map.modes[0].runs(), map.modes[0].scripts), (Some(Flow::Arena), true));
    assert_eq!(programs.rows(&loaded, "echo_arena").unwrap().len(), 1, "without the optional one");
    assert!(programs.rows(&loaded, "echo_combat").unwrap().is_empty(), "nothing runs with relay");

    let (loaded, programs) = load_all(&good("step_missing_so_instead"), &host).unwrap();
    assert_eq!((loaded.map.modes[0].runs(), loaded.map.modes[0].scripts), (Some(Flow::Social), false));
    assert!(programs.rows(&loaded, "echo_arena").unwrap().is_empty());
}

#[test]
fn a_server_without_scripts_says_so() {
    let koth = fs::read(Path::new(env!("CARGO_MANIFEST_DIR")).join("examples/koth_yard.server.json")).unwrap();
    let have: Vec<_> = Capability::ALL.into_iter().filter(|c| *c != Capability::Scripts).collect();
    assert_eq!(load_with(&koth, &have).unwrap_err()[0].code, Code::Needs);
    let loaded = load_with(&good("everything"), &have).unwrap();
    assert_eq!(loaded.map.modes[0].runs(), Some(Flow::Social), "takes needs scripts, so instead runs");
    assert!(loaded.map.scripts.programs[0].text.is_empty());

    let mut loaded = load_with(&koth, &Capability::ALL).unwrap();
    let limits = Limits { allow_missing_steps: true, ..Limits::default() };
    let programs = programs::load::<Server>(&mut loaded, &limits).unwrap();
    assert!(programs.missing_steps().any(|(_, steps)| !steps.is_empty()));
}

/// Cuts and changed bytes: every file is taken or refused, nothing panics.
fn damage(rounds: usize) {
    let mut state = 1u64;
    let mut random = |below: usize| {
        state ^= state >> 12;
        state ^= state << 25;
        state ^= state >> 27;
        (state.wrapping_mul(0x2545_F491_4F6C_DD1D) >> 33) as usize % below
    };
    let files = ["yard", "everything", "stock_arena"].map(good);
    for round in 0..rounds {
        let mut bytes = files[round % files.len()].clone();
        for _ in 0..=random(3) {
            let at = random(bytes.len());
            match random(4) {
                0 => bytes.truncate(at.max(1)),
                1 => bytes[at] = random(256) as u8,
                2 => bytes[at] = b"0123456789-.eE[]{},:\"truefalsn"[random(30)],
                _ => {
                    let end = (at + random(20)).min(bytes.len());
                    bytes.drain(at..end);
                    if bytes.is_empty() {
                        bytes.push(b' ');
                    }
                }
            }
        }
        if let Ok(mut loaded) = load_with(&bytes, &Capability::ALL) {
            let _ = programs::load::<Server>(&mut loaded, &Limits::default());
        }
    }
}

#[test]
fn damaged_files_never_panic() {
    damage(3_000);
}

/// Once per release: `cargo test --release -- --ignored`
#[test]
#[ignore = "takes about a minute"]
fn damaged_files_never_panic_long() {
    damage(200_000);
}
